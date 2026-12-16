#!/usr/bin/env python3
"""Automated unittest suite for scripts/vise-manage.py."""

from __future__ import annotations

import hashlib
import importlib.util
import io
import json
import os
import shutil
import signal
import struct
import subprocess
import sys
import tarfile
import tempfile
import unittest
import zipfile
from unittest.mock import patch
from pathlib import Path
from typing import Dict, Iterable, List, Optional, Tuple

SCRIPT_DIR = Path(__file__).resolve().parent
CLI_PATH = SCRIPT_DIR / "vise-manage.py"
POWERSHELL = shutil.which("pwsh") or shutil.which("powershell.exe")


def build_minimal_pe64(exports: Iterable[str], imports: Iterable[str] = ()) -> bytes:
    """Construct a valid minimal PE32+ (x86_64) DLL with optional export and import directories."""
    export_names = [name.encode("ascii") for name in exports]
    import_names = [name.encode("ascii") for name in imports]

    dos_header = bytearray(0x80)
    dos_header[0:2] = b"MZ"
    struct.pack_into("<I", dos_header, 0x3C, 0x80)  # e_lfanew = 0x80

    # Build .edata section payload at RVA 0x2000, file offset 0x200
    edata_rva = 0x2000
    edata_raw_off = 0x200

    edata = bytearray()
    if export_names:
        num = len(export_names)
        # Layout inside .edata:
        #   0x00..0x27 : IMAGE_EXPORT_DIRECTORY (40 bytes)
        #   0x28..     : AddressOfFunctions (4 * num)
        #   ...        : AddressOfNames (4 * num)
        #   ...        : AddressOfNameOrdinals (2 * num)
        #   ...        : ASCII strings (null-terminated)
        funcs_off = 40
        names_off = funcs_off + 4 * num
        ords_off = names_off + 4 * num
        strings_off = ords_off + 2 * num

        name_rvas: List[int] = []
        string_blob = bytearray()
        dll_name_rva = edata_rva + strings_off
        string_blob.extend(b"test.dll\x00")
        for nm in export_names:
            name_rvas.append(edata_rva + strings_off + len(string_blob))
            string_blob.extend(nm + b"\x00")

        edata.extend(bytearray(40))
        struct.pack_into(
            "<IIIIIIIIII",
            edata,
            0,
            0,  # Characteristics
            0,  # TimeDateStamp
            0,  # Major/MinorVersion
            dll_name_rva,  # Name
            1,  # Base
            num,  # NumberOfFunctions
            num,  # NumberOfNames
            edata_rva + funcs_off,  # AddressOfFunctions
            edata_rva + names_off,  # AddressOfNames
            edata_rva + ords_off,  # AddressOfNameOrdinals
        )
        for i in range(num):
            edata.extend(struct.pack("<I", 0x1000 + i * 16))
        for rva in name_rvas:
            edata.extend(struct.pack("<I", rva))
        for i in range(num):
            edata.extend(struct.pack("<H", i))
        edata.extend(string_blob)

    edata_virt_size = len(edata)
    edata_raw_size = ((max(len(edata), 1) + 0x1FF) // 0x200) * 0x200
    edata_padded = bytes(edata).ljust(edata_raw_size, b"\x00")

    idata_rva = 0x3000
    idata_raw_off = edata_raw_off + edata_raw_size
    idata = bytearray()
    if import_names:
        desc_table_size = (len(import_names) + 1) * 20
        str_blob = bytearray()
        for dll in import_names:
            name_rva = idata_rva + desc_table_size + len(str_blob)
            str_blob.extend(dll + b"\x00")
            idata.extend(struct.pack("<IIIII", 0, 0, 0, name_rva, idata_rva))
        idata.extend(bytes(20))  # Null terminator IMAGE_IMPORT_DESCRIPTOR
        idata.extend(str_blob)

    idata_virt_size = len(idata)
    idata_raw_size = ((max(len(idata), 1) + 0x1FF) // 0x200) * 0x200 if import_names else 0
    idata_padded = bytes(idata).ljust(idata_raw_size, b"\x00") if import_names else b""

    num_sections = 2 if import_names else 1
    pe_sig = b"PE\x00\x00"
    opt_size = 240  # Standard PE32+ Optional Header size (112 + 16*8)
    coff = struct.pack(
        "<HHIIIHH",
        0x8664,  # Machine: AMD64
        num_sections,  # NumberOfSections
        0,  # TimeDateStamp
        0,  # PointerToSymbolTable
        0,  # NumberOfSymbols
        opt_size,
        0x2022,  # Characteristics: EXECUTABLE_IMAGE | LARGE_ADDRESS_AWARE | DLL
    )

    opt = bytearray(opt_size)
    struct.pack_into("<H", opt, 0, 0x020B)  # PE32+ Magic
    struct.pack_into("<I", opt, 56, 0x5000 if import_names else 0x4000)  # SizeOfImage
    struct.pack_into("<I", opt, 60, 0x200)  # SizeOfHeaders
    struct.pack_into("<I", opt, 108, 16)  # NumberOfRvaAndSizes
    if export_names:
        struct.pack_into("<II", opt, 112, edata_rva, edata_virt_size)
    if import_names:
        struct.pack_into("<II", opt, 120, idata_rva, idata_virt_size)

    sec = bytearray(40)
    sec[0:6] = b".edata"
    struct.pack_into("<IIII", sec, 8, edata_virt_size, edata_rva, edata_raw_size, edata_raw_off)
    struct.pack_into("<I", sec, 36, 0x40000040)

    sec_bytes = bytes(sec)
    if import_names:
        sec2 = bytearray(40)
        sec2[0:6] = b".idata"
        struct.pack_into("<IIII", sec2, 8, idata_virt_size, idata_rva, idata_raw_size, idata_raw_off)
        struct.pack_into("<I", sec2, 36, 0x40000040)
        sec_bytes += bytes(sec2)

    headers = bytes(dos_header) + pe_sig + coff + bytes(opt) + sec_bytes
    assert len(headers) <= edata_raw_off
    return headers.ljust(edata_raw_off, b"\x00") + edata_padded + idata_padded


def build_minimal_elf64(exports: Iterable[str]) -> bytes:
    """Construct a valid minimal ELF64 x86-64 shared object (ET_DYN) with SHT_DYNSYM."""
    export_names = [name.encode("ascii") for name in exports]

    # Section 0: SHT_NULL
    # Section 1: SHT_STRTAB (.dynstr)
    # Section 2: SHT_DYNSYM (.dynsym)
    dynstr = bytearray(b"\x00")
    dynsym = bytearray(24)  # STN_UNDEF null symbol

    for nm in export_names:
        name_off = len(dynstr)
        dynstr.extend(nm + b"\x00")
        st_info = (1 << 4) | 2  # STB_GLOBAL | STT_FUNC
        dynsym.extend(
            struct.pack("<IBBHQQ", name_off, st_info, 0, 1, 0x1000, 16)
        )

    dynstr_off = 64
    dynsym_off = dynstr_off + len(dynstr)
    # Align to 8 bytes
    pad_len = (8 - (dynsym_off % 8)) % 8
    dynsym_off += pad_len
    shoff = dynsym_off + len(dynsym)
    sh_pad = (8 - (shoff % 8)) % 8
    shoff += sh_pad

    ehdr = bytearray(64)
    ehdr[0:4] = b"\x7fELF"
    ehdr[4] = 2  # ELFCLASS64
    ehdr[5] = 1  # ELFDATA2LSB
    ehdr[6] = 1  # EV_CURRENT
    struct.pack_into("<HHI", ehdr, 16, 3, 62, 1)  # ET_DYN, EM_X86_64, EV_CURRENT
    struct.pack_into("<QQQ", ehdr, 24, 0, 0, shoff)  # e_entry, e_phoff, e_shoff
    struct.pack_into("<IHHHHHH", ehdr, 48, 0, 64, 0, 0, 64, 3, 0)  # e_shnum=3, e_shentsize=64

    sh0 = bytes(64)
    sh1 = struct.pack(
        "<IIQQQQIIQQ",
        0,  # sh_name
        3,  # SHT_STRTAB
        2,  # SHF_ALLOC
        0,
        dynstr_off,
        len(dynstr),
        0,
        0,
        1,
        0,
    )
    sh2 = struct.pack(
        "<IIQQQQIIQQ",
        0,  # sh_name
        11,  # SHT_DYNSYM
        2,  # SHF_ALLOC
        0,
        dynsym_off,
        len(dynsym),
        1,  # sh_link -> section 1 (.dynstr)
        1,  # sh_info
        8,
        24,  # sh_entsize
    )

    return bytes(ehdr) + bytes(dynstr) + (b"\x00" * pad_len) + bytes(dynsym) + (b"\x00" * sh_pad) + sh0 + sh1 + sh2


def sample_profile_bytes() -> bytes:
    return (
        json.dumps(
            {
                "schema": "vise.profile.v1",
                "build": "1.0.2.1",
                "executable": "game_scarlett_master.exe",
                "pe_image_size": 184995840,
                "coff_timestamp": "0x6AF783D4",
                "hooks": {
                    "script_tick": {
                        "rva": "0x03DE2550",
                        "prologue": "41 57 41 56",
                        "patch_len": 19,
                    },
                    "script_context": {
                        "rva": "0x00A54D90",
                        "prologue": "56 48 83 EC 30",
                    },
                },
            },
            indent=2,
        )
        + "\n"
    ).encode("utf-8")


def sample_natives_bytes(count: int = 1200) -> bytes:
    natives = [
        {
            "hash": f"0x{0x1000000000000000 + i:016X}",
            "name": f"TEST::NATIVE_{i}",
            "rva": f"0x{0x04000000 + i * 16:08X}",
        }
        for i in range(count)
    ]
    return (
        json.dumps(
            {
                "schema": "vise.native_map.v1",
                "build": "1.0.2.1",
                "natives": natives,
            }
        )
        + "\n"
    ).encode("utf-8")


def run_cli(*cli_args: str, env: dict[str, str] | None = None) -> subprocess.CompletedProcess[str]:
    return subprocess.run(
        [sys.executable, str(CLI_PATH), *cli_args],
        capture_output=True,
        text=True,
        check=False,
        env=env,
    )


class ViseManageTests(unittest.TestCase):
    def _create_windows_bundle_zip(self, zip_path: Path, ini_override: str | None = None) -> None:
        prefix = "VISE-Runner-Bundle-0.1.0-windows-x64/"
        with zipfile.ZipFile(zip_path, "w") as zf:
            zf.writestr(prefix + "xinput1_4.dll", build_minimal_pe64(["XInputGetState"]))
            zf.writestr(prefix + "vise_core.dll", build_minimal_pe64(["vise_core_bootstrap"]))
            zf.writestr(
                prefix + "plugins/vise-menu.asi",
                build_minimal_pe64(["vise_plugin_init", "vise_plugin_shutdown"]),
            )
            zf.writestr(
                prefix + "plugins/vise-luau.asi",
                build_minimal_pe64(
                    ["vise_plugin_init", "vise_plugin_shutdown", "vise_luau_watch_directory"]
                ),
            )
            zf.writestr(prefix + "profiles/1.0.2.1.json", sample_profile_bytes())
            zf.writestr(prefix + "profiles/natives.1.0.2.1.json", sample_natives_bytes())
            zf.writestr(prefix + "scripts/vise_trainer.luau", b"vise.log('trainer')\n")
            if ini_override is not None:
                zf.writestr(prefix + "vise.ini", ini_override.encode("utf-8"))

    def _create_linux_bundle_tar(self, tar_path: Path) -> None:
        prefix = "VISE-Linux-Runner-Bundle-0.1.0-linux-x64/"
        files = {
            prefix + "libvise_core.so": build_minimal_elf64(["vise_core_bootstrap_utf8"]),
            prefix + "plugins/libvise-luau.so": build_minimal_elf64(
                ["vise_plugin_init", "vise_plugin_shutdown", "vise_luau_watch_directory"]
            ),
            prefix + "profiles/1.0.2.1.json": sample_profile_bytes(),
            prefix + "profiles/natives.1.0.2.1.json": sample_natives_bytes(),
            prefix + "scripts/heartbeat.luau": b"vise.log('hb')\n",
            prefix + "vise.ini": b"[vise]\ntick_hz = 60\nenable_luau_watch = true\n",
        }
        files[prefix + "scripts/lib/ui_kit_atlas.png"] = b"atlas"
        files[prefix + "scripts/examples/ui_kit_examples/banner.png"] = b"banner"
        files[prefix + "scripts/personal.png"] = b"not a bundled UI asset"
        files[prefix + "SHA256SUMS.txt"] = "".join(
            f"{hashlib.sha256(data).hexdigest()}  {name[len(prefix):]}\n" for name, data in files.items()
        ).encode()
        with tarfile.open(tar_path, "w:gz") as tf:
            for name, payload in files.items():
                ti = tarfile.TarInfo(name=name)
                ti.size = len(payload)
                tf.addfile(ti, io.BytesIO(payload))

    def test_game_tick_config_key(self) -> None:
        import importlib.util

        spec = importlib.util.spec_from_file_location("vise_manage_game_tick", str(CLI_PATH))
        assert spec is not None and spec.loader is not None
        mod = importlib.util.module_from_spec(spec)
        sys.modules["vise_manage_game_tick"] = mod
        spec.loader.exec_module(mod)

        # A vise.ini from before game_tick: the default, frame.
        old = mod.parse_vise_ini_text("[vise]\ntick_hz = 60\n")
        self.assertTrue(old.ok, old.errors)
        self.assertEqual(old.config["game_tick"], "frame")
        for value, want in (("frame", "frame"), ("FIXED", "fixed")):
            parsed = mod.parse_vise_ini_text(f"[vise]\ngame_tick = {value}\n")
            self.assertTrue(parsed.ok, parsed.errors)
            self.assertEqual(parsed.config["game_tick"], want)
        bad = mod.parse_vise_ini_text("[vise]\ngame_tick = 60\n")
        self.assertFalse(bad.ok)
        self.assertIn("invalid game_tick", " ".join(bad.errors))
        # New installs write it out, and it validates.
        default = mod.parse_vise_ini_text(mod.DEFAULT_VISE_INI)
        self.assertTrue(default.ok, default.errors)
        self.assertIn("game_tick = frame", mod.DEFAULT_VISE_INI)
        # A likely typo points at the key.
        self.assertEqual(mod.INI_KEY_ALIAS_HINTS.get("tick_mode"), "game_tick")

    def test_text_label_limits_in_vise_ini(self) -> None:
        spec = importlib.util.spec_from_file_location("vise_manage_text_labels", str(CLI_PATH))
        assert spec is not None and spec.loader is not None
        mod = importlib.util.module_from_spec(spec)
        sys.modules[spec.name] = mod
        spec.loader.exec_module(mod)

        default = mod.parse_vise_ini_text("[vise]\n")
        self.assertEqual(default.config["text_label_max_overrides"], 256)
        self.assertEqual(default.config["text_label_store_kib"], 256)
        custom = mod.parse_vise_ini_text(
            "[vise]\ntext_label_max_overrides = 512\ntext_label_store_kib = 128\n"
        )
        self.assertTrue(custom.ok, custom.errors)
        self.assertEqual(custom.config["text_label_max_overrides"], 512)
        self.assertEqual(custom.config["text_label_store_kib"], 128)

        clamped = mod.parse_vise_ini_text(
            "[vise]\ntext_label_max_overrides = 0\ntext_label_store_kib = 99999999999999\n"
        )
        self.assertTrue(clamped.ok, clamped.errors)
        self.assertEqual(clamped.config["text_label_max_overrides"], 1)
        self.assertEqual(clamped.config["text_label_store_kib"], 1024)
        self.assertEqual(len(clamped.clamped_limits), 2)
        bad = mod.parse_vise_ini_text("[vise]\ntext_label_store_kib = 1MiB\n")
        self.assertFalse(bad.ok)

    def test_install_autodetects_americas_launcher_runner_patterns(self) -> None:
        with tempfile.TemporaryDirectory() as tmp:
            root = Path(tmp).resolve()
            bundle = root / "bundle.zip"
            self._create_windows_bundle_zip(bundle)
            sources = root / "AmericasLauncher" / "sources"
            release = sources / "fork" / "target" / "release"
            release.mkdir(parents=True)
            env = dict(os.environ, APPDATA=str(root / "roaming"), LOCALAPPDATA=str(root))
            for prefix in ("larp", "scarlett", "thanos", "kittygasm", "dilih", "jaxe",
                           "vodka", "gimzzy", "minixs", "darner", "victory", "oceandrive"):
                with self.subTest(prefix=prefix):
                    exe = release / f"{prefix.upper()}-custom.exe"
                    exe.touch()
                    try:
                        result = run_cli("install", "--bundle", str(bundle), "--dry-run", "--json", env=env)
                        self.assertEqual(result.returncode, 0, result.stdout + result.stderr)
                        self.assertEqual(Path(json.loads(result.stdout)["target"]), release)
                    finally:
                        exe.unlink()
            result = run_cli("install", "--bundle", str(bundle), env=env)
            self.assertNotEqual(result.returncode, 0)
            self.assertIn("No runner folder was auto-detected", result.stderr)
            (release / "vodka.exe").touch()
            other = sources / "other" / "target" / "release"
            other.mkdir(parents=True)
            (other / "dilih.exe").touch()
            result = run_cli("install", "--bundle", str(bundle), env=env)
            self.assertNotEqual(result.returncode, 0)
            self.assertIn("Multiple runner folders found", result.stderr)
            self.assertIn(str(release), result.stderr)
            self.assertIn(str(other), result.stderr)

    def test_install_skips_setup_and_uninstall_programs(self) -> None:
        with tempfile.TemporaryDirectory() as tmp:
            root = Path(tmp).resolve()
            bundle = root / "bundle.zip"
            self._create_windows_bundle_zip(bundle)
            downloads = root / "AmericasLauncher" / "sources" / "downloads"
            downloads.mkdir(parents=True)
            env = dict(os.environ, APPDATA=str(root / "roaming"), LOCALAPPDATA=str(root))
            for name in ("VODKA-Setup.exe", "larp_installer.exe", "unins000.exe"):
                with self.subTest(name=name):
                    exe = downloads / name
                    exe.touch()
                    try:
                        result = run_cli("install", "--bundle", str(bundle), "--dry-run", "--json", env=env)
                        self.assertNotEqual(result.returncode, 0, result.stdout + result.stderr)
                        self.assertIn("No runner folder was auto-detected", result.stdout + result.stderr)
                    finally:
                        exe.unlink()
            (downloads / "vodka.exe").touch()
            (downloads / "VODKA-Setup.exe").touch()
            result = run_cli("install", "--bundle", str(bundle), "--dry-run", "--json", env=env)
            self.assertEqual(result.returncode, 0, result.stdout + result.stderr)
            self.assertEqual(Path(json.loads(result.stdout)["target"]), downloads)

    def test_install_detects_packaged_forks_and_launcher_runtimes(self) -> None:
        with tempfile.TemporaryDirectory() as tmp:
            root = Path(tmp).resolve()
            bundle = root / "bundle.zip"
            self._create_windows_bundle_zip(bundle)
            for launcher_path, name in (
                ("local/Aura/engine", "aura.exe"),
                ("local/Ignition/Aura/bin", "AURA.exe"),
                ("local/Ignition/DILIH/bin", "dilih.exe"),
                ("roaming/Ignition/Jaxe/bin", "jaxe.exe"),
                ("local/XSEmu/runners/clancy/bin", "clancy.exe"),
                ("local/VILauncher/target/sousa/release", "sousa.exe"),
                ("local/ViceLauncher/ports/minixs/app/bin", "MiniXS.exe"),
                ("local/MiniVI-Launcher/builds/v1", "MiniVI.exe"),
                ("local/LarpLauncher/DILIH-1.3.1/bin", "larp.exe"),
                ("local/Programs/VODKA Launcher", "vodka.exe"),
                ("local/Programs/ReVIve/runtime", "revive-runtime.exe"),
                ("local/Ravana/target/dist", "ravana.exe"),
                ("local/JustCity", "JustCity.exe"),
                ("local/AmericasLauncher/sources/SandBar/target/x86_64-pc-windows-msvc/release", "victory.exe"),
            ):
                with self.subTest(path=launcher_path, exe=name):
                    folder = root / launcher_path
                    folder.mkdir(parents=True)
                    exe = folder / name
                    exe.touch()
                    try:
                        env = dict(os.environ, APPDATA=str(root / "roaming"), LOCALAPPDATA=str(root / "local"))
                        args = ("install", "--bundle", str(bundle), "--dry-run", "--json")
                        detected = run_cli(*args, env=env)
                        self.assertEqual(detected.returncode, 0, detected.stdout + detected.stderr)
                        self.assertEqual(Path(json.loads(detected.stdout)["target"]), folder)
                        if folder.name == "engine":
                            redirected = run_cli(*args, "--target", str(folder.parent), env=env)
                            self.assertEqual(redirected.returncode, 0, redirected.stdout + redirected.stderr)
                            self.assertEqual(Path(json.loads(redirected.stdout)["target"]), folder)
                    finally:
                        exe.unlink()

    def test_install_detects_configured_vilauncher_workspace(self) -> None:
        with tempfile.TemporaryDirectory() as tmp:
            root = Path(tmp).resolve()
            bundle = root / "bundle.zip"
            self._create_windows_bundle_zip(bundle)
            settings = root / "roaming" / "VILauncher" / "settings.json"
            settings.parent.mkdir(parents=True)
            workspace = root / "custom workspace"
            settings.write_text(json.dumps({"install_dir": str(workspace)}), encoding="utf-8")
            output = workspace / "target" / "JustNowaa_JustCity" / "release"
            output.mkdir(parents=True)
            (output / "darner.exe").touch()
            env = dict(os.environ, APPDATA=str(settings.parent.parent), LOCALAPPDATA=str(root / "local"))
            result = run_cli("install", "--bundle", str(bundle), "--dry-run", "--json", env=env)
            self.assertEqual(result.returncode, 0, result.stdout + result.stderr)
            self.assertEqual(Path(json.loads(result.stdout)["target"]), output)

    def test_install_detects_unknown_forks_only_in_runner_layouts(self) -> None:
        with tempfile.TemporaryDirectory() as tmp:
            root = Path(tmp).resolve()
            bundle = root / "bundle.zip"
            self._create_windows_bundle_zip(bundle)
            launcher = root / "AmericasLauncher"
            launcher.mkdir()
            custom = root / "external"
            (launcher / "config.json").write_text(json.dumps({"customRunnersDir": str(custom)}), encoding="utf-8-sig")
            build = custom / "sources" / "unknown" / "target" / "release"
            build.mkdir(parents=True)
            for name in ("renamed-win64.exe", "renamed-updater.exe", "crashreporter.exe"):
                (build / name).touch()
            for label, names in (
                ("setup", ("setup.exe", "unins000.exe", "XSEmuLauncher.exe")),
                ("ambiguous", ("unknown.exe", "other.exe")),
                ("raw", ("proposed.exe", "game_scarlett_master.exe", "common.RPF")),
            ):
                rejected = launcher / "sources" / label / "target" / "release"
                rejected.mkdir(parents=True)
                for name in names:
                    (rejected / name).touch()
            env = dict(os.environ, APPDATA=str(root / "roaming"), LOCALAPPDATA=str(root))
            args = ("install", "--bundle", str(bundle), "--json")
            result = run_cli(*args, env=env)
            self.assertEqual(result.returncode, 0, result.stdout + result.stderr)
            self.assertEqual(Path(json.loads(result.stdout)["target"]), build)
            self.assertTrue((build / "xinput1_4.dll").is_file())

            runner = root / "extra"
            bin_dir = runner / "bin"
            bin_dir.mkdir(parents=True)
            (bin_dir / "another-fork.exe").touch()
            result = run_cli(*args, "--target", str(runner), env=env)
            self.assertIn("Raw GTA VI game data folder", json.loads(result.stdout)["error"])
            (runner / "config.toml").touch()
            (runner / "common.rpf").touch()
            result = run_cli(*args, "--target", str(runner), env=env)
            self.assertIn("Raw GTA VI game data folder", json.loads(result.stdout)["error"])
            (runner / "common.rpf").unlink()
            result = run_cli(*args, "--target", str(runner), env=env)
            self.assertEqual(result.returncode, 0, result.stdout + result.stderr)
            self.assertEqual(Path(json.loads(result.stdout)["target"]), bin_dir)
            self.assertFalse((runner / "xinput1_4.dll").exists())
            self.assertTrue((bin_dir / "xinput1_4.dll").is_file())

    def test_install_autodetects_configured_vodka_runtime(self) -> None:
        with tempfile.TemporaryDirectory() as tmp:
            root = Path(tmp).resolve()
            bundle = root / "bundle.zip"
            self._create_windows_bundle_zip(bundle)
            runtime = root / "custom runtime" / "vodka.exe"
            runtime.parent.mkdir()
            runtime.touch()
            launcher = root / "launcher" / "vodka-launcher.exe"
            launcher.parent.mkdir()
            launcher.touch()
            (launcher.parent / "VODKA-Setup.exe").touch()
            appdata = root / "roaming"
            config = appdata / "app.skuza.vodka" / "launcher-config.json"
            config.parent.mkdir(parents=True)
            env = dict(os.environ, APPDATA=str(appdata), LOCALAPPDATA=str(root / "local"))
            args = ("install", "--bundle", str(bundle), "--dry-run", "--json")

            for path in (launcher, root / "missing" / "vodka.exe", Path("vodka.exe")):
                with self.subTest(path=path):
                    config.write_text(json.dumps({"paths": {"larpExe": str(path)}}), encoding="utf-8")
                    result = run_cli(*args, env=env)
                    self.assertEqual(result.returncode, 2, result.stdout + result.stderr)
                    self.assertIn("No runner folder was auto-detected", json.loads(result.stdout)["error"])

            result = run_cli("install", "--target", str(launcher.parent), "--bundle", str(bundle), env=env)
            self.assertNotEqual(result.returncode, 0)
            self.assertIn("Select the folder containing vodka.exe", result.stderr)
            self.assertFalse((launcher.parent / "xinput1_4.dll").exists())

            config.write_text(json.dumps({"paths": {"larpExe": str(runtime)}}), encoding="utf-8-sig")
            result = run_cli(*args, env=env)
            self.assertEqual(result.returncode, 0, result.stdout + result.stderr)
            self.assertEqual(Path(json.loads(result.stdout)["target"]), runtime.parent)

    def test_install_rejects_raw_data_and_redirects_runner_root(self) -> None:
        with tempfile.TemporaryDirectory() as tmp:
            root = Path(tmp).resolve()
            bundle = root / "bundle.zip"
            self._create_windows_bundle_zip(bundle)
            for marker in ("common.RPF", "game_scarlett_master.exe", "bin"):
                with self.subTest(marker=marker):
                    target = root / marker
                    target.mkdir()
                    (target / "unrelated.exe").touch()
                    marker_path = target / marker
                    if marker == "bin":
                        marker_path.mkdir()
                    else:
                        marker_path.touch()
                    result = run_cli("install", "--target", str(target), "--bundle", str(bundle))
                    self.assertNotEqual(result.returncode, 0)
                    self.assertIn("Raw GTA VI game data folder", result.stderr)
                    self.assertIn("Select the runner folder", result.stderr)
                    self.assertFalse((target / "xinput1_4.dll").exists())

            runner_root = root / "bin"
            runner_bin = runner_root / "bin"
            (runner_bin / "kittygasm-test.exe").touch()
            result = run_cli("install", "--target", str(runner_root), "--bundle", str(bundle))
            self.assertEqual(result.returncode, 0, result.stdout + result.stderr)
            self.assertTrue((runner_bin / "xinput1_4.dll").is_file())
            self.assertFalse((runner_root / "xinput1_4.dll").exists())
            result = run_cli("uninstall", "--target", str(runner_root))
            self.assertEqual(result.returncode, 0, result.stdout + result.stderr)
            self.assertFalse((runner_bin / "xinput1_4.dll").exists())

    def test_install_no_trainer_skips_menu_and_preserves_existing_trainer(self) -> None:
        with tempfile.TemporaryDirectory() as tmp:
            root = Path(tmp).resolve()
            bundle = root / "bundle.zip"
            self._create_windows_bundle_zip(bundle)
            target = root / "runner"
            trainer = target / "plugins" / "vise-menu.asi"
            args = ("install", "--target", str(target), "--bundle", str(bundle), "--platform", "windows")
            result = run_cli(*args, "--no-trainer")
            self.assertEqual(result.returncode, 0, result.stdout + result.stderr)
            self.assertFalse(trainer.exists())
            self.assertTrue((target / "xinput1_4.dll").is_file())
            self.assertIn(f"Drop .asi mods into {target / 'plugins'}", result.stdout)
            self.assertIn(f"Drop .luau scripts into {target / 'scripts'}", result.stdout)
            self.assertIn("Another loader's xinput1_4.dll", result.stdout)

            result = run_cli(*args)
            self.assertEqual(result.returncode, 0, result.stdout + result.stderr)
            original = trainer.read_bytes()
            result = run_cli(*args, "--without-menu")
            self.assertEqual(result.returncode, 0, result.stdout + result.stderr)
            self.assertEqual(trainer.read_bytes(), original)
            result = run_cli("uninstall", "--target", str(target))
            self.assertEqual(result.returncode, 0, result.stdout + result.stderr)
            self.assertFalse(trainer.exists())

    def test_install_dry_run_real_preserve_config_and_saves(self) -> None:
        with tempfile.TemporaryDirectory() as tmp:
            root = Path(tmp)
            bundle_zip = root / "bundle.zip"
            # Start from a legacy bundle config to verify both defaults are updated.
            self._create_windows_bundle_zip(
                bundle_zip, ini_override="[vise]\ntick_hz = 60\nenable_overlay = false\n[luau]\nmax_scripts = 8\n"
            )

            target = root / "runner"
            target.mkdir()
            # Pre-existing user save & runner files that must NEVER be touched
            save_dir = target / "data" / "7952987A"
            save_dir.mkdir(parents=True)
            save_file = save_dir / "save01.sav"
            save_payload = b"USER_SAVE_BYTES_DO_NOT_TOUCH_12345"
            save_file.write_bytes(save_payload)
            runner_cfg = target / "victory.toml"
            runner_cfg.write_text("fullscreen = false\n", encoding="utf-8")

            # 1. Dry-run must not write any files
            res = run_cli(
                "install",
                "--target",
                str(target),
                "--bundle",
                str(bundle_zip),
                "--platform",
                "windows",
                "--dry-run",
            )
            self.assertEqual(res.returncode, 0, res.stderr)
            self.assertIn("[dry-run]", res.stdout)
            self.assertFalse((target / "vise_core.dll").exists())
            self.assertFalse((target / "vise.ini").exists())

            # 2. Real install
            res = run_cli(
                "install",
                "--target",
                str(target),
                "--bundle",
                str(bundle_zip),
                "--platform",
                "windows",
            )
            self.assertEqual(res.returncode, 0, res.stderr)
            self.assertTrue((target / "xinput1_4.dll").is_file())
            self.assertTrue((target / "vise_core.dll").is_file())
            self.assertTrue((target / "plugins" / "vise-menu.asi").is_file())
            self.assertTrue((target / "plugins" / "vise-luau.asi").is_file())
            self.assertTrue((target / "profiles" / "1.0.2.1.json").is_file())
            self.assertTrue((target / "profiles" / "natives.1.0.2.1.json").is_file())
            self.assertTrue((target / "scripts" / "vise_trainer.luau").is_file())

            # Verify the new defaults on a fresh install.
            ini_text = (target / "vise.ini").read_text(encoding="utf-8")
            self.assertIn("enable_overlay = true", ini_text)
            self.assertIn("max_scripts = 32", ini_text)

            # Verify user saves & runner config untouched
            self.assertEqual(save_file.read_bytes(), save_payload)
            self.assertEqual(runner_cfg.read_text(encoding="utf-8"), "fullscreen = false\n")

            # 3. Customize vise.ini and re-run install -> must preserve vise.ini
            custom_ini = "[vise]\ntick_hz = 120\nlog_level = debug\nenable_overlay = false\n"
            (target / "vise.ini").write_text(custom_ini, encoding="utf-8")
            res2 = run_cli(
                "install",
                "--target",
                str(target),
                "--bundle",
                str(bundle_zip),
                "--platform",
                "windows",
            )
            self.assertEqual(res2.returncode, 0, res2.stderr)
            self.assertEqual((target / "vise.ini").read_text(encoding="utf-8"), custom_ini)

            # 4. --force-config resets vise.ini to the current defaults.
            res3 = run_cli(
                "install",
                "--target",
                str(target),
                "--bundle",
                str(bundle_zip),
                "--platform",
                "windows",
                "--force-config",
            )
            self.assertEqual(res3.returncode, 0, res3.stderr)
            forced_ini = (target / "vise.ini").read_text(encoding="utf-8")
            self.assertIn("tick_hz = 60", forced_ini)
            self.assertIn("enable_overlay = true", forced_ini)
            self.assertIn("max_scripts = 32", forced_ini)
            self.assertEqual(save_file.read_bytes(), save_payload)

    def test_install_linux_tar_gz_and_directory_bundle(self) -> None:
        with tempfile.TemporaryDirectory() as tmp:
            root = Path(tmp)
            tar_path = root / "VISE-Linux-Runner-Bundle-0.1.0-linux-x64.tar.gz"
            self._create_linux_bundle_tar(tar_path)

            target = root / "xmem_runner"
            res = run_cli(
                "install",
                "--target",
                str(target),
                "--bundle",
                str(tar_path),
                "--platform",
                "auto",
            )
            self.assertEqual(res.returncode, 0, res.stderr)
            self.assertTrue((target / "libvise_core.so").is_file())
            self.assertTrue((target / "plugins" / "libvise-luau.so").is_file())
            self.assertTrue((target / "profiles" / "1.0.2.1.json").is_file())
            self.assertTrue((target / "scripts" / "heartbeat.luau").is_file())
            self.assertIn("enable_overlay = true", (target / "vise.ini").read_text(encoding="utf-8"))

            self.assertIn("Verified 9 bundle SHA-256 checksums", res.stdout)
            self.assertEqual((target / "scripts/lib/ui_kit_atlas.png").read_bytes(), b"atlas")
            self.assertEqual((target / "scripts/examples/ui_kit_examples/banner.png").read_bytes(), b"banner")
            self.assertFalse((target / "scripts/personal.png").exists())
            if os.name != "nt":
                self.assertTrue(os.access(target / "libvise_core.so", os.X_OK))

            # Also verify directory bundle install
            dir_bundle = root / "dir_bundle"
            (dir_bundle / "plugins").mkdir(parents=True)
            (dir_bundle / "profiles").mkdir(parents=True)
            (dir_bundle / "libvise_core.so").write_bytes(build_minimal_elf64(["vise_core_bootstrap_utf8"]))
            (dir_bundle / "profiles" / "1.0.2.1.json").write_bytes(sample_profile_bytes())
            (dir_bundle / "profiles" / "natives.1.0.2.1.json").write_bytes(sample_natives_bytes())
            target2 = root / "xmem_runner2"
            res_dir = run_cli(
                "install",
                "--target",
                str(target2),
                "--bundle",
                str(dir_bundle),
                "--platform",
                "linux",
            )
            self.assertEqual(res_dir.returncode, 0, res_dir.stderr)
            self.assertTrue((target2 / "libvise_core.so").is_file())

    def test_install_rejects_archive_path_traversal(self) -> None:
        with tempfile.TemporaryDirectory() as tmp:
            root = Path(tmp)
            evil_zip = root / "evil.zip"
            with zipfile.ZipFile(evil_zip, "w") as zf:
                zf.writestr("../escape.dll", b"evil")
                zf.writestr("vise_core.dll", build_minimal_pe64(["vise_core_bootstrap"]))

            target = root / "runner"
            target.mkdir()
            res = run_cli("install", "--target", str(target), "--bundle", str(evil_zip))
            self.assertNotEqual(res.returncode, 0)
            self.assertIn("traversal", res.stderr.lower())
            self.assertFalse((root / "escape.dll").exists())

            evil_tar = root / "evil.tar.gz"
            with tarfile.open(evil_tar, "w:gz") as tf:
                ti = tarfile.TarInfo(name="../../escape.so")
                data = b"evil"
                ti.size = len(data)
                tf.addfile(ti, io.BytesIO(data))

            res_tar = run_cli(
                "install",
                "--target",
                str(target),
                "--bundle",
                str(evil_tar),
                "--platform",
                "linux",
            )
            self.assertNotEqual(res_tar.returncode, 0)
            self.assertIn("traversal", res_tar.stderr.lower())

    def test_install_rejects_names_windows_cannot_store(self) -> None:
        # Windows drops a trailing dot or space and opens a device for CON, NUL, AUX.txt, ...,
        # so such an entry would write over another file or go nowhere.
        cases = [
            "vise_core.dll.",
            "vise_core.dll ",
            "plugins/readme.txt.",
            "CON",
            "nul.txt",
            "plugins/Aux.dll",
            "com1",
            "lpt9.log",
            "scripts/con .luau",
        ]
        for bad in cases:
            with self.subTest(name=bad), tempfile.TemporaryDirectory() as tmp:
                root = Path(tmp)
                bundle = root / "odd.zip"
                with zipfile.ZipFile(bundle, "w") as zf:
                    zf.writestr("vise_core.dll", build_minimal_pe64(["vise_core_bootstrap"]))
                    zf.writestr(bad, b"evil")
                target = root / "runner"
                target.mkdir()
                res = run_cli("install", "--target", str(target), "--bundle", str(bundle))
                self.assertNotEqual(res.returncode, 0, res.stdout + res.stderr)
                self.assertIn("windows cannot store", res.stderr.lower())
                self.assertFalse((target / "vise_core.dll").exists())

        # Names that only look close stay allowed.
        with tempfile.TemporaryDirectory() as tmp:
            root = Path(tmp)
            bundle = root / "fine.zip"
            with zipfile.ZipFile(bundle, "w") as zf:
                zf.writestr("vise_core.dll", build_minimal_pe64(["vise_core_bootstrap"]))
                zf.writestr("scripts/console.luau", b"-- ok")
                zf.writestr("scripts/lib/null_helpers.luau", b"-- ok")
                zf.writestr("docs/com10.txt", b"ok")
            target = root / "runner"
            target.mkdir()
            res = run_cli("install", "--target", str(target), "--bundle", str(bundle))
            self.assertNotIn("windows cannot store", (res.stdout + res.stderr).lower())

    def test_doctor_healthy_windows_and_linux_json(self) -> None:
        with tempfile.TemporaryDirectory() as tmp:
            root = Path(tmp)
            # Windows healthy runner
            win_zip = root / "win.zip"
            self._create_windows_bundle_zip(win_zip)
            win_dir = root / "win_runner"
            self.assertEqual(
                run_cli("install", "--target", str(win_dir), "--bundle", str(win_zip)).returncode,
                0,
            )
            (win_dir / "vise.log").write_text(
                "\n".join(
                    [
                        f"[INFO] vise_core bootstrap started; root={win_dir}",
                        "[INFO] matched target image: build='1.0.2.1' executable='game_scarlett_master.exe' base=0x00007FFB2A510000 image_size=184995840 coff_timestamp=0x6AF783D4",
                        "[INFO] live native handler verification: verified=6814, skipped=15",
                        "[INFO] live native discovery complete: named=6814, pdata_total=6805, total_registered=6814",
                        "[INFO] loaded plugin 'vise-luau.asi'",
                        "[INFO] loaded plugin 'vise-menu.asi'",
                        "[INFO] plugin directory load complete: loaded=2, failed=0",
                        f"[INFO] luau directory watch active: '{win_dir / 'scripts'}'",
                        "[INFO] script-thread inline hook installed at 0x00007FFB2E2F2550 (rva=0x03DE2550, patch_len=19)",
                    ]
                )
                + "\n",
                encoding="utf-8",
            )

            res_win = run_cli("doctor", "--target", str(win_dir), "--json")
            self.assertEqual(res_win.returncode, 0, res_win.stdout + res_win.stderr)
            report = json.loads(res_win.stdout)
            self.assertEqual(report["schema"], "vise.doctor.v1")
            self.assertEqual(report["platform"], "windows")
            self.assertEqual(report["status"], "healthy")
            self.assertEqual(report["log"]["matched_image"]["base"], "0x00007FFB2A510000")
            self.assertEqual(report["log"]["verified_natives"], 6814)
            self.assertEqual(report["log"]["loaded_plugins"], ["vise-luau.asi", "vise-menu.asi"])
            self.assertEqual(report["log"]["script_thread_hook"]["status"], "installed")

            # Linux healthy runner
            lin_tar = root / "lin.tar.gz"
            self._create_linux_bundle_tar(lin_tar)
            lin_dir = root / "lin_runner"
            self.assertEqual(
                run_cli(
                    "install",
                    "--target",
                    str(lin_dir),
                    "--bundle",
                    str(lin_tar),
                    "--platform",
                    "linux",
                ).returncode,
                0,
            )
            (lin_dir / "vise.log").write_text(
                "\n".join(
                    [
                        f"[INFO] libvise_core.so bootstrap started; root={lin_dir}",
                        "[INFO] matched target image via /proc/self/maps: build='1.0.2.1' executable='game_scarlett_master.exe' base=0x00007F0010000000 image_size=184995840 coff_timestamp=0x6AF783D4",
                        "[INFO] live native handler verification: verified=6814, skipped=15",
                        "[INFO] loaded plugin 'libvise-luau.so'",
                        "[INFO] plugin directory load complete: loaded=1, failed=0",
                        f"[INFO] luau directory watch active: '{lin_dir / 'scripts'}'",
                        "[INFO] script-thread inline hook installed at 0x00007F0013DE2550 (rva=0x03DE2550, patch_len=19)",
                    ]
                )
                + "\n",
                encoding="utf-8",
            )
            res_lin = run_cli("doctor", "--target", str(lin_dir), "--json")
            self.assertEqual(res_lin.returncode, 0, res_lin.stdout + res_lin.stderr)
            lin_report = json.loads(res_lin.stdout)
            self.assertEqual(lin_report["platform"], "linux")
            self.assertEqual(lin_report["status"], "healthy")
            self.assertEqual(lin_report["log"]["matched_image"]["base"], "0x00007F0010000000")

    def test_doctor_detects_broken_config_bad_plugin_and_log_errors(self) -> None:
        with tempfile.TemporaryDirectory() as tmp:
            root = Path(tmp)
            win_zip = root / "win.zip"
            self._create_windows_bundle_zip(win_zip)
            target = root / "broken_runner"
            self.assertEqual(
                run_cli("install", "--target", str(target), "--bundle", str(win_zip)).returncode,
                0,
            )

            # Break vise.ini
            (target / "vise.ini").write_text(
                "[vise]\ntick_hz = 999\nbogus_key = yes\nplugins_dir = ../escape\n",
                encoding="utf-8",
            )
            # Drop a plugin missing vise_plugin_init
            (target / "plugins" / "no_init.asi").write_bytes(build_minimal_pe64(["some_other_fn"]))
            # Write vise.log with warnings and errors
            (target / "vise.log").write_text(
                "\n".join(
                    [
                        "[WARN] script-thread inline hook skipped (mprotect denied)",
                        "[WARN] failed to load profile 'schema.json': unknown profile field '$schema'",
                        "[ERROR] failed to load plugin 'no_init.asi': missing vise_plugin_init",
                        "[INFO] plugin directory load complete: loaded=2, failed=1",
                    ]
                )
                + "\n",
                encoding="utf-8",
            )

            res = run_cli("doctor", "--target", str(target), "--json")
            self.assertEqual(res.returncode, 1)
            report = json.loads(res.stdout)
            self.assertEqual(report["status"], "unhealthy")
            self.assertFalse(report["config"]["ok"])
            self.assertGreaterEqual(len(report["config"]["errors"]), 3)
            self.assertEqual(report["log"]["script_thread_hook"]["status"], "skipped")
            self.assertEqual(len(report["log"]["errors"]), 1)
            self.assertIn("vise-manage plugins disable", report["log"]["errors"][0]["fix"])
            self.assertEqual(len(report["log"]["warnings"]), 2)
            self.assertTrue(report["log"]["warnings"][0]["fix"])
            self.assertIn("profiles/1.0.2.1.json", report["log"]["warnings"][1]["fix"])

            bad_plugin = next(p for p in report["plugins"] if p["name"] == "no_init.asi")
            self.assertTrue(bad_plugin["valid_binary"])
            self.assertFalse(bad_plugin["exports_vise_plugin_init"])

    def test_plugins_and_scripts_enable_disable_list_and_json(self) -> None:
        with tempfile.TemporaryDirectory() as tmp:
            root = Path(tmp)
            win_zip = root / "win.zip"
            self._create_windows_bundle_zip(win_zip)
            target = root / "runner"
            self.assertEqual(
                run_cli("install", "--target", str(target), "--bundle", str(win_zip)).returncode,
                0,
            )

            # Disable plugin by stem
            res_dis = run_cli("plugins", "disable", "vise-menu", "--target", str(target))
            self.assertEqual(res_dis.returncode, 0, res_dis.stderr)
            self.assertFalse((target / "plugins" / "vise-menu.asi").exists())
            self.assertTrue((target / "plugins" / ".disabled" / "vise-menu.asi").is_file())

            # List plugins --json
            res_list = run_cli("plugins", "list", "--target", str(target), "--json")
            self.assertEqual(res_list.returncode, 0, res_list.stderr)
            pdata = json.loads(res_list.stdout)
            states = {p["name"]: p["state"] for p in pdata["plugins"]}
            self.assertEqual(states["vise-menu.asi"], "disabled")
            self.assertEqual(states["vise-luau.asi"], "enabled")

            # Re-enable plugin by full name
            res_en = run_cli("plugins", "enable", "vise-menu.asi", "--target", str(target))
            self.assertEqual(res_en.returncode, 0, res_en.stderr)
            self.assertTrue((target / "plugins" / "vise-menu.asi").is_file())
            self.assertFalse((target / "plugins" / ".disabled" / "vise-menu.asi").exists())

            # Disable script by stem
            res_sdis = run_cli("scripts", "disable", "vise_trainer", "--target", str(target))
            self.assertEqual(res_sdis.returncode, 0, res_sdis.stderr)
            self.assertFalse((target / "scripts" / "vise_trainer.luau").exists())
            self.assertTrue((target / "scripts" / ".disabled" / "vise_trainer.luau").is_file())

            # List scripts --json
            res_slist = run_cli("scripts", "list", "--target", str(target), "--json")
            self.assertEqual(res_slist.returncode, 0, res_slist.stderr)
            sdata = json.loads(res_slist.stdout)
            self.assertEqual(sdata["scripts"][0]["name"], "vise_trainer.luau")
            self.assertEqual(sdata["scripts"][0]["state"], "disabled")

            # Re-enable script
            res_sen = run_cli("scripts", "enable", "vise_trainer.luau", "--target", str(target))
            self.assertEqual(res_sen.returncode, 0, res_sen.stderr)
            self.assertTrue((target / "scripts" / "vise_trainer.luau").is_file())

    def test_path_traversal_rejected_on_plugins_and_scripts(self) -> None:
        with tempfile.TemporaryDirectory() as tmp:
            root = Path(tmp)
            target = root / "runner"
            (target / "plugins").mkdir(parents=True)
            (target / "scripts").mkdir(parents=True)
            (target / "vise_core.dll").write_bytes(build_minimal_pe64(["vise_core_bootstrap"]))
            (target / "vise.ini").write_text("[vise]\ntick_hz = 60\n", encoding="utf-8")

            bad_names = [
                "../vise_core.dll",
                "..\\vise_core.dll",
                "../vise.ini",
                "/etc/passwd",
                "C:\\Windows\\System32\\cmd.exe",
                "sub/mod.asi",
                "sub\\mod.luau",
                "..",
                ".disabled",
                "a..b.asi",
            ]
            for bad in bad_names:
                for cmd in ("plugins", "scripts"):
                    for action in ("disable", "enable"):
                        res = run_cli(cmd, action, bad, "--target", str(target))
                        self.assertNotEqual(
                            res.returncode,
                            0,
                            f"Expected rejection for {cmd} {action} {bad!r}",
                        )

            # Ensure critical files outside plugins/scripts were never moved
            self.assertTrue((target / "vise_core.dll").is_file())
            self.assertTrue((target / "vise.ini").is_file())

    def test_doctor_corrupted_profiles_and_bad_elf64(self) -> None:
        with tempfile.TemporaryDirectory() as tmp:
            root = Path(tmp)
            lin_tar = root / "lin.tar.gz"
            self._create_linux_bundle_tar(lin_tar)
            target = root / "lin_bad"
            self.assertEqual(
                run_cli(
                    "install",
                    "--target",
                    str(target),
                    "--bundle",
                    str(lin_tar),
                    "--platform",
                    "linux",
                ).returncode,
                0,
            )

            # Corrupt 1.0.2.1.json and remove natives catalog
            (target / "profiles" / "1.0.2.1.json").write_text("{not valid json", encoding="utf-8")
            (target / "profiles" / "natives.1.0.2.1.json").unlink()
            # Add an ELF64 plugin missing vise_plugin_init and a corrupt plugin
            (target / "plugins" / "no_init.so").write_bytes(build_minimal_elf64(["other_symbol"]))
            (target / "plugins" / "corrupt.so").write_bytes(b"NOT_AN_ELF_FILE")

            res = run_cli("doctor", "--target", str(target), "--platform", "linux", "--json")
            self.assertEqual(res.returncode, 1)
            report = json.loads(res.stdout)
            self.assertEqual(report["status"], "unhealthy")
            self.assertFalse(report["profiles"]["build_profile_ok"])
            self.assertFalse(report["profiles"]["natives_catalog_ok"])

            by_name = {p["name"]: p for p in report["plugins"]}
            self.assertTrue(by_name["no_init.so"]["valid_binary"])
            self.assertFalse(by_name["no_init.so"]["exports_vise_plugin_init"])
            self.assertFalse(by_name["corrupt.so"]["valid_binary"])

    def test_new_mod_delegates_to_scaffolder(self) -> None:
        with tempfile.TemporaryDirectory() as tmp:
            luau_dir = Path(tmp) / "my_luau_mod"
            res = run_cli(
                "new-mod",
                "TestCliMod",
                "--template",
                "luau",
                "--out",
                str(luau_dir),
                "--author",
                "Tester",
            )
            self.assertEqual(res.returncode, 0, res.stdout + res.stderr)
            self.assertTrue((luau_dir / "test_cli_mod.luau").is_file())
            self.assertTrue((luau_dir / ".luaurc").is_file())
            self.assertTrue((luau_dir / ".vscode" / "settings.json").is_file())

            cpp_dir = Path(tmp) / "my_cpp_mod"
            res_cpp = run_cli(
                "new-mod",
                "TestCppMod",
                "--template",
                "cpp",
                "--out",
                str(cpp_dir),
                "--author",
                "Tester",
            )
            self.assertEqual(res_cpp.returncode, 0, res_cpp.stdout + res_cpp.stderr)
            self.assertTrue((cpp_dir / "CMakeLists.txt").is_file())
            self.assertTrue((cpp_dir / "src" / "plugin.cpp").is_file())

    def test_lookup_natives_vehicles_explosions_mods_radio_weapons_and_json(self) -> None:
        # 1. Native by name
        res_nat = run_cli("lookup", "PLAYER::GET_PLAYER_PED", "--kind", "native", "--json")
        self.assertEqual(res_nat.returncode, 0, res_nat.stderr)
        data_nat = json.loads(res_nat.stdout)
        self.assertEqual(data_nat["schema"], "vise.lookup.v1")
        self.assertEqual(data_nat["build"], "1.0.2.1")
        self.assertGreaterEqual(data_nat["returned"], 1)
        self.assertEqual(data_nat["results"][0]["name"], "PLAYER::GET_PLAYER_PED")
        self.assertTrue(data_nat["results"][0]["hash"].startswith("0x"))
        self.assertTrue(data_nat["results"][0]["rva"].startswith("0x"))

        # 2. Native by 64-bit hex hash (canonical + discovered unnamed native)
        res_hex = run_cli("lookup", "0x5192505EB68D5FDD", "--kind", "native", "--json")
        self.assertEqual(res_hex.returncode, 0, res_hex.stderr)
        data_hex = json.loads(res_hex.stdout)
        self.assertEqual(data_hex["results"][0]["name"], "AICOVERPOINT::TASK_ENTER_COVER")

        res_disc = run_cli("lookup", "0xF03D6B0B7AB5351B", "--kind", "native", "--json")
        self.assertEqual(res_disc.returncode, 0, res_disc.stderr)
        data_disc = json.loads(res_disc.stdout)
        self.assertEqual(data_disc["results"][0]["name"], "AUDIO::_ADD_BLACKBOARD_DATA_ARRAY")
        self.assertTrue(data_disc["results"][0].get("discovered_unnamed"))

        # 3. Vehicle lookup
        res_veh = run_cli("lookup", "bmx", "--kind", "vehicle", "--json")
        self.assertEqual(res_veh.returncode, 0, res_veh.stderr)
        data_veh = json.loads(res_veh.stdout)
        self.assertEqual(data_veh["results"][0]["kind"], "vehicle")
        self.assertEqual(data_veh["results"][0]["name"], "bmx")
        self.assertEqual(data_veh["results"][0]["mm3_lo64"], "0x70D54E4D43616BCB")
        self.assertEqual(data_veh["results"][0]["category"], "bicycles")

        # 4. Explosion tags: ROCKET=38 and FLASHBANG=53
        res_rocket = run_cli("lookup", "ROCKET", "--kind", "explosion", "--json")
        self.assertEqual(res_rocket.returncode, 0, res_rocket.stderr)
        data_rocket = json.loads(res_rocket.stdout)
        rocket_entry = next(r for r in data_rocket["results"] if r["name"] == "EXP_TAG_ROCKET")
        self.assertEqual(rocket_entry["id"], 38)

        res_flash = run_cli("lookup", "FLASHBANG", "--kind", "explosion", "--json")
        self.assertEqual(res_flash.returncode, 0, res_flash.stderr)
        data_flash = json.loads(res_flash.stdout)
        flash_entry = next(r for r in data_flash["results"] if r["name"] == "EXP_TAG_FLASHBANG")
        self.assertEqual(flash_entry["id"], 53)

        # Tabular output sanity check
        res_tbl = run_cli("lookup", "rocket", "--kind", "explosion")
        self.assertEqual(res_tbl.returncode, 0, res_tbl.stderr)
        self.assertIn("EXP_TAG_ROCKET", res_tbl.stdout)
        self.assertIn("id=38", res_tbl.stdout)

        # 5. Vehicle mod shop item + protagonist PersChar hash
        res_mod = run_cli("lookup", "NITROUS_BOOST_BASIC", "--kind", "mod", "--json")
        self.assertEqual(res_mod.returncode, 0, res_mod.stderr)
        data_mod = json.loads(res_mod.stdout)
        self.assertEqual(data_mod["results"][0]["name"], "NITROUS_BOOST_BASIC")
        self.assertEqual(data_mod["results"][0]["hash"], "0x587B20F4")
        self.assertEqual(data_mod["results"][0]["slot"], "BOOST")

        res_jason = run_cli("lookup", "jason", "--kind", "mod", "--json")
        self.assertEqual(res_jason.returncode, 0, res_jason.stderr)
        data_jason = json.loads(res_jason.stdout)
        jason_entry = next(r for r in data_jason["results"] if r["name"] == "player_jason")
        self.assertEqual(jason_entry["perschar_hash"], "0x072B3FF4")

        # 6. Radio genre, weapon, and --limit cap
        res_radio = run_cli("lookup", "Radio_Genre_All", "--kind", "radio", "--json")
        self.assertEqual(res_radio.returncode, 0, res_radio.stderr)
        self.assertEqual(json.loads(res_radio.stdout)["results"][0]["index"], 0)

        res_weap = run_cli("lookup", "WEAPON_UNARMED", "--kind", "weapon", "--json")
        self.assertEqual(res_weap.returncode, 0, res_weap.stderr)
        self.assertEqual(json.loads(res_weap.stdout)["results"][0]["hash"], "0xA2719263")

        res_lim = run_cli("lookup", "a", "--kind", "vehicle", "--limit", "3", "--json")
        self.assertEqual(res_lim.returncode, 0, res_lim.stderr)
        data_lim = json.loads(res_lim.stdout)
        self.assertEqual(data_lim["returned"], 3)
        self.assertGreater(data_lim["total_matches"], 3)

    def test_cmd_test_forwards_bail_and_list_flags(self) -> None:
        import argparse
        import importlib.util
        import tempfile
        from unittest import mock

        spec = importlib.util.spec_from_file_location("vise_manage_mod_test_flags", str(CLI_PATH))
        assert spec is not None and spec.loader is not None
        mod = importlib.util.module_from_spec(spec)
        sys.modules["vise_manage_mod_test_flags"] = mod
        spec.loader.exec_module(mod)

        with tempfile.TemporaryDirectory() as tmp:
            mod_dir = Path(tmp) / "my-mod"
            mod_dir.mkdir()
            fake_runner = Path(tmp) / "vise-mod-test"
            fake_runner.write_text("", encoding="utf-8")
            captured: list[list[str]] = []

            def fake_run(cmd, check=False):
                captured.append(list(cmd))
                return argparse.Namespace(returncode=0)

            args = argparse.Namespace(
                repo=str(CLI_PATH.parent.parent),
                runner=str(fake_runner),
                path=str(mod_dir),
                tests=None,
                filter=None,
                seconds=None,
                verbose=False,
                keep=False,
                bail=True,
                list_tests=True,
                json_out=None,
                junit_out=None,
                watch=False,
            )
            with mock.patch.object(mod.subprocess, "run", side_effect=fake_run):
                rc = mod.cmd_test(args)
            self.assertEqual(rc, 0)
            self.assertEqual(len(captured), 1)
            self.assertIn("--bail", captured[0])
            self.assertIn("--list", captured[0])

    def test_test_finds_runner_and_forwards_options(self) -> None:
        import importlib.util

        spec = importlib.util.spec_from_file_location("vise_manage_mod_test", str(CLI_PATH))
        assert spec is not None and spec.loader is not None
        mod = importlib.util.module_from_spec(spec)
        sys.modules["vise_manage_mod_test"] = mod
        spec.loader.exec_module(mod)

        with tempfile.TemporaryDirectory() as tmp:
            # Long path names: on a CI runner the temp folder can be an 8.3 short name (RUNNER~1).
            repo = Path(tmp).resolve() / "vise"
            (repo / "scripts" / "lib").mkdir(parents=True)
            (repo / "scripts" / "lib" / "vise_test.luau").write_text("return {}\n", encoding="utf-8")
            (repo / "profiles").mkdir()
            (repo / "profiles" / "natives.1.0.2.1.json").write_text("{}\n", encoding="utf-8")
            mod_dir = Path(tmp).resolve() / "my_mod"
            (mod_dir / "tests").mkdir(parents=True)

            # No runner anywhere: a clear error, nothing run.
            env_without = {k: v for k, v in os.environ.items() if k != "VISE_MOD_TEST"}
            with patch.dict(os.environ, env_without, clear=True), patch.object(mod.subprocess, "run") as run:
                self.assertEqual(mod.main(["test", str(mod_dir), "--repo", str(repo)]), 2)
                run.assert_not_called()

            # The newest build is used, with the repository's lib and natives map.
            old = repo / "build-old" / "hosts" / "mod-test" / mod.MOD_TEST_EXE
            new = repo / "build" / "hosts" / "mod-test" / "Release" / mod.MOD_TEST_EXE
            for exe in (old, new):
                exe.parent.mkdir(parents=True)
                exe.write_bytes(b"stub")
            os.utime(old, (1_000_000_000, 1_000_000_000))
            with patch.dict(os.environ, env_without, clear=True), patch.object(mod.subprocess, "run") as run:
                run.return_value = subprocess.CompletedProcess([], 1)
                rc = mod.main(
                    ["test", str(mod_dir), "--repo", str(repo), "--filter", "warp", "--seconds", "30", "--verbose"]
                )
                self.assertEqual(rc, 1)
                cmd = run.call_args.args[0]
            self.assertEqual(Path(cmd[0]).resolve(), new.resolve())
            self.assertEqual(Path(cmd[1]), mod_dir.resolve())
            self.assertEqual(Path(cmd[cmd.index("--lib") + 1]), repo / "scripts" / "lib")
            self.assertEqual(Path(cmd[cmd.index("--natives") + 1]), repo / "profiles" / "natives.1.0.2.1.json")
            self.assertEqual(cmd[cmd.index("--filter") + 1], "warp")
            self.assertEqual(float(cmd[cmd.index("--seconds") + 1]), 30.0)
            self.assertIn("--verbose", cmd)
            self.assertNotIn("--keep", cmd)

            # A build folder one level down (docs/runner-integration.md builds into build/luau-x64).
            nested = repo / "build" / "luau-x64" / "hosts" / "mod-test" / "Release" / mod.MOD_TEST_EXE
            nested.parent.mkdir(parents=True)
            nested.write_bytes(b"stub")
            os.utime(new, (1_100_000_000, 1_100_000_000))
            with patch.dict(os.environ, env_without, clear=True), patch.object(mod.subprocess, "run") as run:
                run.return_value = subprocess.CompletedProcess([], 0)
                self.assertEqual(mod.main(["test", str(mod_dir), "--repo", str(repo)]), 0)
                self.assertEqual(Path(run.call_args.args[0][0]).resolve(), nested.resolve())

            # --runner wins over the build, and a missing one is an error.
            chosen = Path(tmp) / "elsewhere" / mod.MOD_TEST_EXE
            chosen.parent.mkdir()
            chosen.write_bytes(b"stub")
            with patch.object(mod.subprocess, "run") as run:
                run.return_value = subprocess.CompletedProcess([], 0)
                self.assertEqual(mod.main(["test", str(mod_dir), "--repo", str(repo), "--runner", str(chosen)]), 0)
                self.assertEqual(Path(run.call_args.args[0][0]), chosen.resolve())
            with patch.object(mod.subprocess, "run") as run:
                missing = str(Path(tmp) / "nope.exe")
                self.assertEqual(mod.main(["test", str(mod_dir), "--repo", str(repo), "--runner", missing]), 2)
                run.assert_not_called()

            # --json and --junit are forwarded cleanly.
            junit_file = Path(tmp) / "out" / "junit.xml"
            with patch.object(mod.subprocess, "run") as run:
                run.return_value = subprocess.CompletedProcess([], 0)
                rc = mod.main(
                    [
                        "test",
                        str(mod_dir),
                        "--repo",
                        str(repo),
                        "--runner",
                        str(chosen),
                        "--json",
                        "-",
                        "--junit",
                        str(junit_file),
                    ]
                )
                self.assertEqual(rc, 0)
                cmd = run.call_args.args[0]
            self.assertEqual(cmd[cmd.index("--json") + 1], "-")
            self.assertEqual(Path(cmd[cmd.index("--junit") + 1]), junit_file.resolve())

            # _snapshot_luau_tree tracks .luau changes and ignores dot-folders like .data/.
            (mod_dir / "main.luau").write_text("vise.log('v1')\n", encoding="utf-8")
            (mod_dir / ".data").mkdir()
            (mod_dir / ".data" / "ignored.luau").write_text("x\n", encoding="utf-8")
            snap1 = mod._snapshot_luau_tree(mod_dir)
            self.assertEqual(len(snap1), 1)
            (mod_dir / "main.luau").write_text("vise.log('v2_longer')\n", encoding="utf-8")
            snap2 = mod._snapshot_luau_tree(mod_dir)
            self.assertNotEqual(snap1, snap2)

            # --watch re-runs when a .luau file changes.
            calls = []

            def fake_run(cmd_list, check=False):
                calls.append(cmd_list)
                return subprocess.CompletedProcess([], 0)

            def fake_sleep(_interval):
                (mod_dir / "main.luau").write_text("vise.log('v3_changed_again')\n", encoding="utf-8")

            with patch.object(mod.subprocess, "run", side_effect=fake_run), patch.object(
                mod.time, "sleep", side_effect=fake_sleep
            ):
                rc = mod._run_mod_test_watch([str(chosen), str(mod_dir)], mod_dir, None, poll_interval=0.01, max_runs=2)
                self.assertEqual(rc, 0)
                self.assertEqual(len(calls), 2)

    def test_validate_forwards_max_source_bytes(self) -> None:
        with tempfile.TemporaryDirectory() as tmp:
            big = Path(tmp) / "big.luau"
            big.write_bytes(b"-- " + b"a" * (300 * 1024 - 3))

            res_default = run_cli("validate", str(big), "--strict", "--json")
            self.assertEqual(res_default.returncode, 1, res_default.stdout + res_default.stderr)
            self.assertIn("262144-byte", res_default.stdout)

            res_raised = run_cli(
                "validate", str(big), "--strict", "--json", "--max-source-bytes", "524288"
            )
            self.assertEqual(res_raised.returncode, 0, res_raised.stdout + res_raised.stderr)
            self.assertTrue(json.loads(res_raised.stdout)["passed"])

    def test_validate_valid_and_invalid_luau_scripts(self) -> None:
        with tempfile.TemporaryDirectory() as tmp:
            root = Path(tmp)
            good_script = root / "good_mod.luau"
            good_script.write_text(
                "\n".join(
                    [
                        "-- Valid VISE Luau script",
                        "vise.on_tick(function(_dt: number)",
                        '    if not vise.native.available() then return end',
                        '    local _ok, _h = pcall(vise.native.call, "CLOCK::GET_CLOCK_HOURS", "->i32")',
                        '    local _ok2, _p = pcall(vise.native.call, "PLAYER::GET_PLAYER_PED", "i32->h", 0)',
                        "end)",
                    ]
                )
                + "\n",
                encoding="utf-8",
            )
            res_ok = run_cli("validate", str(good_script), "--strict", "--json")
            self.assertEqual(res_ok.returncode, 0, res_ok.stdout + res_ok.stderr)
            ok_data = json.loads(res_ok.stdout)
            self.assertEqual(ok_data["schema"], "vise.luau-validator.v1")
            self.assertTrue(ok_data["passed"])
            self.assertEqual(ok_data["summary"]["errors"], 0)
            self.assertEqual(ok_data["summary"]["warnings"], 0)

            bad_script = root / "bad_mod.luau"
            bad_script.write_text(
                "\n".join(
                    [
                        "-- Invalid VISE Luau script",
                        'vise.native.call("PLAYER::FAKE_NONEXISTENT_NATIVE", "->i32")',
                        'vise.native.call("0xDEADBEEF12345678", "->i32")',
                    ]
                )
                + "\n",
                encoding="utf-8",
            )
            res_bad = run_cli("validate", str(bad_script), "--json")
            self.assertEqual(res_bad.returncode, 1, res_bad.stdout + res_bad.stderr)
            bad_data = json.loads(res_bad.stdout)
            self.assertFalse(bad_data["passed"])
            self.assertGreaterEqual(bad_data["summary"]["errors"], 2)

    def test_new_mod_luau_template_passes_strict_validation_and_wave2_refs(self) -> None:
        with tempfile.TemporaryDirectory() as tmp:
            luau_dir = Path(tmp) / "strict_luau_mod"
            res = run_cli(
                "new-mod",
                "StrictWaveTwoMod",
                "--template",
                "luau",
                "--out",
                str(luau_dir),
                "--author",
                "Tester",
            )
            self.assertEqual(res.returncode, 0, res.stdout + res.stderr)
            luau_file = luau_dir / "strict_wave_two_mod.luau"
            self.assertTrue(luau_file.is_file())
            luau_text = luau_file.read_text(encoding="utf-8")
            for token in ("vise.events", "vise.storage", "vise.input", "vise-manage lookup"):
                self.assertIn(token, luau_text)
            # A starter test for `vise-manage test`, outside the folder the game loads scripts from.
            test_file = luau_dir / "tests" / "strict_wave_two_mod.test.luau"
            self.assertTrue(test_file.is_file())
            test_text = test_file.read_text(encoding="utf-8")
            for token in ('require("vise_test")', "T.test(", "strict_wave_two_mod.toggle_hud", "vise-manage.py test"):
                self.assertIn(token, test_text)

            val = run_cli("validate", str(luau_file), "--strict", "--json")
            self.assertEqual(val.returncode, 0, val.stdout + val.stderr)
            val_data = json.loads(val.stdout)
            self.assertTrue(val_data["passed"])
            self.assertEqual(val_data["summary"]["errors"], 0)
            self.assertEqual(val_data["summary"]["warnings"], 0)

            cpp_dir = Path(tmp) / "wave2_cpp_mod"
            res_cpp = run_cli(
                "new-mod",
                "WaveTwoCppMod",
                "--template",
                "cpp",
                "--out",
                str(cpp_dir),
                "--author",
                "Tester",
            )
            self.assertEqual(res_cpp.returncode, 0, res_cpp.stdout + res_cpp.stderr)
            cpp_text = (cpp_dir / "src" / "plugin.cpp").read_text(encoding="utf-8")
            for helper in (
                "vise::game::Protagonist",
                "vise::game::Vehicle",
                "vise::game::Fire",
                "vise::game::Audio",
                "vise::game::Object",
            ):
                self.assertIn(helper, cpp_text)


    def test_install_case_insensitive_vise_ini_cannot_bypass_safety_or_preserve(self) -> None:
        with tempfile.TemporaryDirectory() as tmp:
            root = Path(tmp)
            bundle_zip = root / "upper_ini.zip"
            prefix = "VISE-Runner-Bundle-0.1.0-windows-x64/"
            with zipfile.ZipFile(bundle_zip, "w") as zf:
                zf.writestr(prefix + "xinput1_4.dll", build_minimal_pe64(["XInputGetState"]))
                zf.writestr(prefix + "vise_core.dll", build_minimal_pe64(["vise_core_bootstrap"]))
                zf.writestr(prefix + "profiles/1.0.2.1.json", sample_profile_bytes())
                zf.writestr(prefix + "profiles/natives.1.0.2.1.json", sample_natives_bytes())
                zf.writestr(prefix + "VISE.ini", b"[vise]\ntick_hz = 60\nenable_overlay = true\n")

            target = root / "runner"
            res = run_cli(
                "install", "--target", str(target), "--bundle", str(bundle_zip), "--platform", "windows"
            )
            self.assertEqual(res.returncode, 0, res.stderr)
            self.assertTrue((target / "vise.ini").is_file())
            self.assertNotIn("VISE.ini", {p.name for p in target.iterdir()})
            ini_text = (target / "vise.ini").read_text(encoding="utf-8")
            self.assertIn("enable_overlay = true", ini_text)
            self.assertIn("max_scripts = 32", ini_text)

            # Customize vise.ini and re-install without --force-config -> preserved
            custom_ini = "[vise]\ntick_hz = 120\nenable_overlay = false\n"
            (target / "vise.ini").write_text(custom_ini, encoding="utf-8")
            res2 = run_cli(
                "install", "--target", str(target), "--bundle", str(bundle_zip), "--platform", "windows"
            )
            self.assertEqual(res2.returncode, 0, res2.stderr)
            self.assertEqual((target / "vise.ini").read_text(encoding="utf-8"), custom_ini)
            self.assertNotIn("VISE.ini", {p.name for p in target.iterdir()})

            # Re-install with --force-config -> overwritten with safe default
            res3 = run_cli(
                "install",
                "--target",
                str(target),
                "--bundle",
                str(bundle_zip),
                "--platform",
                "windows",
                "--force-config",
            )
            self.assertEqual(res3.returncode, 0, res3.stderr)
            forced_ini = (target / "vise.ini").read_text(encoding="utf-8")
            self.assertIn("tick_hz = 60", forced_ini)
            self.assertIn("enable_overlay = true", forced_ini)
            self.assertIn("max_scripts = 32", forced_ini)

    def test_lookup_protagonist_and_landmark_kinds(self) -> None:
        res_prot = run_cli("lookup", "jason", "--kind", "protagonist", "--json")
        self.assertEqual(res_prot.returncode, 0, res_prot.stderr)
        data_prot = json.loads(res_prot.stdout)
        self.assertEqual(data_prot["kind"], "protagonist")
        self.assertGreaterEqual(data_prot["returned"], 1)
        self.assertTrue(all(r["kind"] == "protagonist" for r in data_prot["results"]))
        jason = next(r for r in data_prot["results"] if r["name"] == "player_jason")
        self.assertEqual(jason["perschar_hash"], "0x072B3FF4")

        res_lm = run_cli("lookup", "leonida", "--kind", "landmark", "--json")
        self.assertEqual(res_lm.returncode, 0, res_lm.stderr)
        data_lm = json.loads(res_lm.stdout)
        self.assertEqual(data_lm["kind"], "landmark")
        self.assertGreaterEqual(data_lm["returned"], 1)
        self.assertTrue(all(r["kind"] == "landmark" for r in data_lm["results"]))

    def test_json_cli_error_outputs_json_and_exits_2(self) -> None:
        with tempfile.TemporaryDirectory() as tmp:
            missing_dir = Path(tmp) / "does_not_exist"
            res = run_cli("doctor", "--target", str(missing_dir), "--json")
            self.assertEqual(res.returncode, 2)
            self.assertEqual(res.stderr, "")
            payload = json.loads(res.stdout)
            self.assertEqual(set(payload.keys()), {"error"})
            self.assertIn("does not exist", payload["error"])

            res_lookup = run_cli("lookup", "   ", "--json")
            self.assertEqual(res_lookup.returncode, 2)
            self.assertEqual(res_lookup.stderr, "")
            lookup_err = json.loads(res_lookup.stdout)
            self.assertIn("empty", lookup_err["error"].lower())

            res_plain = run_cli("doctor", "--target", str(missing_dir))
            self.assertEqual(res_plain.returncode, 2)
            self.assertIn("Error:", res_plain.stderr)

    def test_doctor_rejects_empty_partial_or_ambiguous_manifests(self) -> None:
        with tempfile.TemporaryDirectory() as tmp:
            root = Path(tmp)
            target = root / "runner"
            self._install_version(root, target, "1")
            path = target / ".vise-manage-manifest.json"
            manifest = json.loads(path.read_text(encoding="utf-8"))
            files = manifest["files"]
            core = next(row for row in files if row["path"] == "vise_core.dll")
            for change in (
                {"files": []},
                {"files": [core, None]},
                {"files": [*files, dict(core, path="VISE_CORE.DLL")]},
                {"files": [dict(core, sha256="short")]},
                {"files": [row for row in files if row != core]},
                {"platform": "linux"},
                {"schema": "unknown"},
            ):
                with self.subTest(change=change):
                    path.write_text(json.dumps({**manifest, **change}), encoding="utf-8")
                    result = run_cli("doctor", "--target", str(target), "--json")
                    report = json.loads(result.stdout)
                    integrity = [c["status"] for c in report["checks"] if c["id"] == "manifest.integrity"]
                    self.assertEqual(integrity, ["warn"])
                    self.assertTrue(report["manifest"]["error"])

    def test_cli_recognizes_one_click_install_and_preserves_edits(self) -> None:
        with tempfile.TemporaryDirectory() as tmp:
            root = Path(tmp)
            target = root / "runner"
            self._install_version(root, target, "1")
            cli = target / ".vise-manage-manifest.json"
            record = json.loads(cli.read_text(encoding="utf-8"))
            hashes = {row["path"]: row["sha256"] for row in record["files"]}
            tool = target / "tools/vise-manage.py"
            tool.parent.mkdir()
            tool.write_bytes(b"# bundled tool")
            hashes["tools/vise-manage.py"] = hashlib.sha256(tool.read_bytes()).hexdigest()
            one_click = target / ".vise-install-manifest.json"
            one_click.write_text(json.dumps({
                "schema": "vise.installer_manifest.v1", "installed_files": list(hashes),
                "file_hashes": hashes,
            }), encoding="utf-8")
            cli.unlink()
            script = target / "scripts/trainer.luau"
            script.write_bytes(b"-- personal edit")
            report = json.loads(run_cli("doctor", "--target", str(target), "--json").stdout)
            self.assertEqual(report["manifest"]["checked"], len(hashes))
            self.assertEqual(report["manifest"]["modified"], ["scripts/trainer.luau"])
            self._install_version(root, target, "2")
            self.assertEqual(script.read_bytes(), b"-- personal edit")
            self.assertEqual((target / "scripts/lib/util.luau").read_bytes(), b"-- util 2\n")
            self.assertFalse(list(target.rglob("*.pre-vise.bak")))
            report = json.loads(run_cli("doctor", "--target", str(target), "--json").stdout)
            self.assertEqual(report["manifest"]["modified"], ["scripts/trainer.luau"])

    def test_partial_manifest_still_protects_known_script_edits(self) -> None:
        with tempfile.TemporaryDirectory() as tmp:
            root = Path(tmp)
            target = root / "runner"
            self._install_version(root, target, "1")
            path = target / ".vise-manage-manifest.json"
            manifest = json.loads(path.read_text(encoding="utf-8"))
            manifest["files"].append(None)
            script = target / "scripts/trainer.luau"
            script.write_bytes(b"-- local edit")
            path.write_text(json.dumps(manifest), encoding="utf-8")
            report = json.loads(run_cli("doctor", "--target", str(target), "--json").stdout)
            self.assertIn("scripts/trainer.luau", report["manifest"]["modified"])
            self.assertTrue(report["manifest"]["error"])
            row = next(r for r in manifest["files"] if r and r["path"] == "scripts/trainer.luau")
            row["path"] = "scripts/Trainer.luau"
            path.write_text(json.dumps(manifest), encoding="utf-8")
            self._install_version(root, target, "2")
            self.assertEqual(script.read_bytes(), b"-- local edit")

    def test_doctor_manifest_sha256_and_scripts_directory_limit(self) -> None:
        with tempfile.TemporaryDirectory() as tmp:
            root = Path(tmp)
            win_zip = root / "win.zip"
            self._create_windows_bundle_zip(win_zip)
            target = root / "runner"
            self.assertEqual(
                run_cli("install", "--target", str(target), "--bundle", str(win_zip)).returncode,
                0,
            )

            # Clean install: manifest matches all files
            res_ok = run_cli("doctor", "--target", str(target), "--json")
            self.assertEqual(res_ok.returncode, 0, res_ok.stdout + res_ok.stderr)
            rep_ok = json.loads(res_ok.stdout)
            self.assertTrue(rep_ok["manifest"]["present"])
            self.assertGreater(rep_ok["manifest"]["checked"], 0)
            self.assertEqual(rep_ok["manifest"]["modified"], [])
            self.assertEqual(rep_ok["manifest"]["missing"], [])
            self.assertTrue(
                any(c["id"] == "manifest.integrity" and c["status"] == "ok" for c in rep_ok["checks"])
            )

            # Modify one installed file, delete another, and exceed 128 entries in scripts/
            (target / "scripts" / "vise_trainer.luau").write_text("-- modified\n", encoding="utf-8")
            (target / "plugins" / "vise-menu.asi").unlink()
            for idx in range(129):
                (target / "scripts" / f"extra_{idx:02d}.txt").write_text("x", encoding="utf-8")

            res_warn = run_cli("doctor", "--target", str(target), "--json")
            self.assertEqual(res_warn.returncode, 0, res_warn.stdout + res_warn.stderr)
            rep_warn = json.loads(res_warn.stdout)
            self.assertIn("scripts/vise_trainer.luau", rep_warn["manifest"]["modified"])
            self.assertIn("plugins/vise-menu.asi", rep_warn["manifest"]["missing"])
            checks_by_id = {c["id"]: c for c in rep_warn["checks"]}
            self.assertEqual(checks_by_id["manifest.modified"]["status"], "warn")
            self.assertEqual(checks_by_id["manifest.missing"]["status"], "warn")
            self.assertEqual(checks_by_id["scripts.directory_limit"]["status"], "warn")
            self.assertIn("128", checks_by_id["scripts.directory_limit"]["message"])

    def test_toggle_item_already_enabled_and_already_disabled_errors(self) -> None:
        with tempfile.TemporaryDirectory() as tmp:
            root = Path(tmp)
            win_zip = root / "win.zip"
            self._create_windows_bundle_zip(win_zip)
            target = root / "runner"
            self.assertEqual(
                run_cli("install", "--target", str(target), "--bundle", str(win_zip)).returncode,
                0,
            )

            # Enabling an already-enabled plugin reports already enabled
            res_pen = run_cli("plugins", "enable", "vise-menu", "--target", str(target))
            self.assertEqual(res_pen.returncode, 2)
            self.assertIn("already enabled", res_pen.stderr.lower())

            res_pen_json = run_cli("plugins", "enable", "vise-menu", "--target", str(target), "--json")
            self.assertEqual(res_pen_json.returncode, 2)
            self.assertIn("already enabled", json.loads(res_pen_json.stdout)["error"].lower())

            # Disabling twice reports already disabled on the second call
            self.assertEqual(
                run_cli("plugins", "disable", "vise-menu", "--target", str(target)).returncode, 0
            )
            res_pdis2 = run_cli("plugins", "disable", "vise-menu", "--target", str(target))
            self.assertEqual(res_pdis2.returncode, 2)
            self.assertIn("already disabled", res_pdis2.stderr.lower())

            # Same for scripts
            res_sen = run_cli("scripts", "enable", "vise_trainer", "--target", str(target))
            self.assertEqual(res_sen.returncode, 2)
            self.assertIn("already enabled", res_sen.stderr.lower())

            self.assertEqual(
                run_cli("scripts", "disable", "vise_trainer", "--target", str(target)).returncode, 0
            )
            res_sdis2 = run_cli("scripts", "disable", "vise_trainer", "--target", str(target))
            self.assertEqual(res_sdis2.returncode, 2)
            self.assertIn("already disabled", res_sdis2.stderr.lower())

    def test_new_mod_with_vscode_installs_modder_kit(self) -> None:
        with tempfile.TemporaryDirectory() as tmp:
            mod_dir = Path(tmp) / "vscode_kit_mod"
            res = run_cli(
                "new-mod",
                "VsCodeKitMod",
                "--template",
                "luau",
                "--out",
                str(mod_dir),
                "--author",
                "Tester",
                "--with-vscode",
            )
            self.assertEqual(res.returncode, 0, res.stdout + res.stderr)
            vscode_dir = mod_dir / ".vscode"
            self.assertTrue(vscode_dir.is_dir())

            tasks_path = vscode_dir / "tasks.json"
            schema_path = vscode_dir / "vise.ini.schema.json"
            luau_snip = vscode_dir / "vise-luau.code-snippets"
            cpp_snip = vscode_dir / "vise-cpp.code-snippets"
            settings_path = vscode_dir / "settings.json"

            for path in (tasks_path, schema_path, luau_snip, cpp_snip, settings_path):
                self.assertTrue(path.is_file(), f"Missing VS Code kit file: {path}")

            tasks_doc = json.loads(tasks_path.read_text(encoding="utf-8"))
            self.assertEqual(tasks_doc.get("version"), "2.0.0")
            labels = [t.get("label", "") for t in tasks_doc.get("tasks", [])]
            self.assertTrue(any("Validate" in lbl for lbl in labels), labels)
            self.assertTrue(any("Offline Luau Demo" in lbl for lbl in labels), labels)

            schema_doc = json.loads(schema_path.read_text(encoding="utf-8"))
            vise_props = schema_doc["properties"]["vise"]["properties"]
            for key in ("tick_hz", "max_scripts", "max_source_bytes", "max_storage_bytes"):
                self.assertIn(key, vise_props)

            luau_snips = json.loads(luau_snip.read_text(encoding="utf-8"))
            all_prefixes = {
                p
                for entry in luau_snips.values()
                for p in (entry.get("prefix") if isinstance(entry.get("prefix"), list) else [entry.get("prefix")])
            }
            for expected_prefix in (
                "vise-math-helpers",
                "vise-menu-bridge",
                "vise-storage-config",
                "vise-native-buf",
            ):
                self.assertIn(expected_prefix, all_prefixes)

            # Standalone mod tasks.json must use --watch (not --scripts-dir) and resolve VISE root paths.
            demo_tasks = [t for t in tasks_doc.get("tasks", []) if "Offline Luau Demo" in t.get("label", "")]
            self.assertEqual(len(demo_tasks), 1)
            self.assertIn("--watch", demo_tasks[0].get("args", []))
            self.assertNotIn("--scripts-dir", demo_tasks[0].get("args", []))
            self.assertIn("${workspaceFolder}", demo_tasks[0].get("args", []))

            val_tasks = [t for t in tasks_doc.get("tasks", []) if "Validate" in t.get("label", "")]
            self.assertEqual(len(val_tasks), 1)
            self.assertTrue(val_tasks[0]["args"][0].endswith("/scripts/vise-manage.py"))
            self.assertFalse(val_tasks[0]["args"][0].startswith("${workspaceFolder}"))

            # Scaffolded .vscode/settings.json must match sdk/vscode/settings.recommended.json keys.
            rec_settings = json.loads((Path(__file__).resolve().parent.parent / "sdk" / "vscode" / "settings.recommended.json").read_text(encoding="utf-8"))
            mod_settings = json.loads(settings_path.read_text(encoding="utf-8"))
            self.assertEqual(set(mod_settings.keys()), set(rec_settings.keys()))

            # C++ mod with --with-vscode must also resolve vise.d.luau to the VISE root.
            cpp_mod_dir = Path(tmp) / "vscode_kit_cpp_mod"
            res_cpp = run_cli(
                "new-mod",
                "VsCodeCppMod",
                "--template",
                "cpp",
                "--out",
                str(cpp_mod_dir),
                "--with-vscode",
            )
            self.assertEqual(res_cpp.returncode, 0, res_cpp.stdout + res_cpp.stderr)
            cpp_settings = json.loads((cpp_mod_dir / ".vscode" / "settings.json").read_text(encoding="utf-8"))
            self.assertTrue(
                cpp_settings["luau-lsp.types.definitionFiles"][0].endswith("/sdk/luau/vise.d.luau")
            )
            self.assertNotEqual(cpp_settings["luau-lsp.types.definitionFiles"][0], "sdk/luau/vise.d.luau")

    def test_vise_ini_luau_limits_validation(self) -> None:
        with tempfile.TemporaryDirectory() as tmp:
            root = Path(tmp)
            win_zip = root / "win.zip"
            self._create_windows_bundle_zip(win_zip)
            target = root / "runner"
            self.assertEqual(
                run_cli("install", "--target", str(target), "--bundle", str(win_zip)).returncode,
                0,
            )

            # Valid configurable Luau limits pass doctor cleanly.
            (target / "vise.ini").write_text(
                "[vise]\n"
                "tick_hz = 60\n"
                "enable_luau_watch = true\n"
                "enable_overlay = false\n"
                "max_scripts = 16\n"
                "max_source_bytes = 131072\n"
                "max_storage_bytes = 262144\n",
                encoding="utf-8",
            )
            res_ok = run_cli("doctor", "--target", str(target), "--json")
            self.assertEqual(res_ok.returncode, 0, res_ok.stdout + res_ok.stderr)
            doc_ok = json.loads(res_ok.stdout)
            checks_ok = {c["id"]: c for c in doc_ok["checks"]}
            self.assertEqual(checks_ok["config.vise_ini"]["status"], "ok")

            # Out-of-range limit fails doctor config check and emits clamping warning.
            (target / "vise.ini").write_text(
                "[vise]\nmax_scripts = 999\n",
                encoding="utf-8",
            )
            res_bad = run_cli("doctor", "--target", str(target), "--json")
            self.assertNotEqual(res_bad.returncode, 0)
            doc_bad = json.loads(res_bad.stdout)
            checks_bad = {c["id"]: c for c in doc_bad["checks"]}
            self.assertEqual(checks_bad["config.vise_ini"]["status"], "error")
            self.assertEqual(checks_bad["config.luau_limit_clamped.max_scripts"]["status"], "warn")
            self.assertIn("clamped to 64", checks_bad["config.luau_limit_clamped.max_scripts"]["message"])

    def test_doctor_warns_when_the_game_watchdog_is_stopped(self) -> None:
        with tempfile.TemporaryDirectory() as tmp:
            root = Path(tmp)
            win_zip = root / "win.zip"
            self._create_windows_bundle_zip(win_zip)
            target = root / "runner"
            self.assertEqual(
                run_cli("install", "--target", str(target), "--bundle", str(win_zip)).returncode,
                0,
            )

            (target / "vise.ini").write_text(
                "[vise]\nstop_game_watchdog = true\n", encoding="utf-8"
            )
            report = json.loads(run_cli("doctor", "--target", str(target), "--json").stdout)
            checks = {c["id"]: c for c in report["checks"]}
            self.assertEqual(checks["config.game_watchdog_stopped"]["status"], "warn")
            self.assertEqual(checks["config.vise_ini"]["status"], "ok")

            (target / "vise.ini").write_text(
                "[vise]\nstop_game_watchdog = maybe\n", encoding="utf-8"
            )
            report = json.loads(run_cli("doctor", "--target", str(target), "--json").stdout)
            messages = [c["message"] for c in report["checks"] if c["id"] == "config.vise_ini"]
            self.assertTrue(
                any(
                    "stop_game_watchdog" in m and "must be true, false, 1, or 0" in m
                    for m in messages
                )
            )

            (target / "vise.ini").write_text("[vise]\nstop_game_watchdog = 0\n", encoding="utf-8")
            report = json.loads(run_cli("doctor", "--target", str(target), "--json").stdout)
            checks = {c["id"]: c for c in report["checks"]}
            self.assertNotIn("config.game_watchdog_stopped", checks)

    def test_doctor_warns_on_clamped_vise_ini_luau_limits(self) -> None:
        with tempfile.TemporaryDirectory() as tmp:
            root = Path(tmp)
            win_zip = root / "win.zip"
            self._create_windows_bundle_zip(win_zip)
            target = root / "runner"
            self.assertEqual(
                run_cli("install", "--target", str(target), "--bundle", str(win_zip)).returncode,
                0,
            )

            # Configure all three Luau limits outside vise-luau clamp bounds.
            (target / "vise.ini").write_text(
                "[vise]\n"
                "max_scripts = 128\n"
                "max_source_bytes = 1024\n"
                "max_storage_bytes = 2097152\n",
                encoding="utf-8",
            )
            res = run_cli("doctor", "--target", str(target), "--json")
            self.assertEqual(res.returncode, 1)
            report = json.loads(res.stdout)
            checks = {c["id"]: c for c in report["checks"]}
            self.assertEqual(checks["config.luau_limit_clamped.max_scripts"]["status"], "warn")
            self.assertIn("64", checks["config.luau_limit_clamped.max_scripts"]["message"])
            self.assertEqual(checks["config.luau_limit_clamped.max_source_bytes"]["status"], "warn")
            self.assertIn("4096", checks["config.luau_limit_clamped.max_source_bytes"]["message"])
            self.assertEqual(checks["config.luau_limit_clamped.max_storage_bytes"]["status"], "warn")
            self.assertIn("1048576", checks["config.luau_limit_clamped.max_storage_bytes"]["message"])

            clamped = {item["key"]: item for item in report["config"]["clamped_limits"]}
            self.assertEqual(clamped["max_scripts"]["clamped"], 64)
            self.assertEqual(clamped["max_source_bytes"]["clamped"], 4096)
            self.assertEqual(clamped["max_storage_bytes"]["clamped"], 1048576)

    def test_doctor_checks_scripts_lib_modules_sizes_syntax_and_safety(self) -> None:
        with tempfile.TemporaryDirectory() as tmp:
            root = Path(tmp)
            win_zip = root / "win.zip"
            self._create_windows_bundle_zip(win_zip)
            target = root / "runner"
            self.assertEqual(
                run_cli("install", "--target", str(target), "--bundle", str(win_zip)).returncode,
                0,
            )

            lib_dir = target / "scripts" / "lib"
            (lib_dir / "util").mkdir(parents=True)
            (lib_dir / "math_helpers.luau").write_text(
                "local M = {}\nfunction M.clamp(v: number, lo: number, hi: number): number\n"
                "    return if v < lo then lo elseif v > hi then hi else v\n"
                "end\nreturn M\n",
                encoding="utf-8",
            )
            (lib_dir / "util" / "vec.luau").write_text(
                "local V = {}\nfunction V.len(x: number, y: number): number return math.sqrt(x*x + y*y) end\nreturn V\n",
                encoding="utf-8",
            )

            # Clean shared modules pass doctor cleanly.
            res_ok = run_cli("doctor", "--target", str(target), "--json")
            self.assertEqual(res_ok.returncode, 0, res_ok.stdout + res_ok.stderr)
            rep_ok = json.loads(res_ok.stdout)
            self.assertEqual(rep_ok["status"], "healthy")
            self.assertEqual(rep_ok["lib_dir"]["count"], 2)
            self.assertEqual(len(rep_ok["lib_modules"]), 2)
            self.assertTrue(all(m["syntax_ok"] and not m["over_size_limit"] for m in rep_ok["lib_modules"]))
            checks_ok = {c["id"]: c for c in rep_ok["checks"]}
            self.assertEqual(checks_ok["scripts.lib_modules"]["status"], "ok")

            # Enforce configured max_source_bytes from vise.ini against scripts/lib/*.luau.
            (target / "vise.ini").write_text(
                "[vise]\n"
                "tick_hz = 60\n"
                "enable_luau_watch = true\n"
                "enable_overlay = false\n"
                "max_source_bytes = 4096\n",
                encoding="utf-8",
            )
            (lib_dir / "oversized.luau").write_text(
                "local Big = {}\n-- " + ("A" * 4500) + "\nreturn Big\n",
                encoding="utf-8",
            )
            (lib_dir / "unsafe_mod.luau").write_text(
                'local _ = require("../escape")\nlocal _x = os.execute\n',
                encoding="utf-8",
            )

            res_warn = run_cli("doctor", "--target", str(target), "--json")
            self.assertEqual(res_warn.returncode, 0, res_warn.stdout + res_warn.stderr)
            rep_warn = json.loads(res_warn.stdout)
            checks_warn = {c["id"]: c for c in rep_warn["checks"]}
            self.assertEqual(checks_warn["lib_module.oversized.size"]["status"], "warn")
            self.assertIn("4096", checks_warn["lib_module.oversized.size"]["message"])
            self.assertEqual(checks_warn["lib_module.unsafe_mod.safety"]["status"], "warn")

            # Raising max_source_bytes clears the oversized warning.
            (target / "vise.ini").write_text(
                "[vise]\n"
                "tick_hz = 60\n"
                "enable_luau_watch = true\n"
                "enable_overlay = false\n"
                "max_source_bytes = 16384\n",
                encoding="utf-8",
            )
            res_raised = run_cli("doctor", "--target", str(target), "--json")
            rep_raised = json.loads(res_raised.stdout)
            checks_raised = {c["id"]: c for c in rep_raised["checks"]}
            self.assertNotIn("lib_module.oversized.size", checks_raised)

            # Syntax error in a shared module fails doctor with error status (rc=1).
            (lib_dir / "broken_syntax.luau").write_text(
                "local B = {\nfunction B.bad(a, b\n    return a + b\nend\nreturn B\n",
                encoding="utf-8",
            )
            res_err = run_cli("doctor", "--target", str(target), "--json")
            self.assertEqual(res_err.returncode, 1)
            rep_err = json.loads(res_err.stdout)
            self.assertEqual(rep_err["status"], "unhealthy")
            checks_err = {c["id"]: c for c in rep_err["checks"]}
            self.assertEqual(checks_err["lib_module.broken_syntax.syntax"]["status"], "error")

    def test_diff_subcommand_markdown_json_and_fail_on_breaking(self) -> None:
        with tempfile.TemporaryDirectory() as tmp:
            root = Path(tmp)
            old_nat = root / "natives_old.json"
            new_nat_ok = root / "natives_new_ok.json"
            new_nat_break = root / "natives_new_break.json"

            old_nat.write_text(
                json.dumps(
                    {
                        "schema": "vise.native_map.v1",
                        "build": "1.0.2.1",
                        "natives": [
                            {"hash": "0x0000000000000001", "name": "PLAYER::GET_PLAYER_PED", "rva": "0x01000000"},
                            {"hash": "0x0000000000000002", "name": "CLOCK::GET_CLOCK_HOURS", "rva": "0x01000100"},
                        ],
                    }
                ),
                encoding="utf-8",
            )
            # Non-breaking: RVA shift + newly added native
            new_nat_ok.write_text(
                json.dumps(
                    {
                        "schema": "vise.native_map.v1",
                        "build": "1.0.3.0",
                        "natives": [
                            {"hash": "0x0000000000000001", "name": "PLAYER::GET_PLAYER_PED", "rva": "0x01000200"},
                            {"hash": "0x0000000000000002", "name": "CLOCK::GET_CLOCK_HOURS", "rva": "0x01000300"},
                            {"hash": "0x0000000000000003", "name": "CLOCK::GET_CLOCK_MINUTES", "rva": "0x01000400"},
                        ],
                    }
                ),
                encoding="utf-8",
            )
            # Breaking: removed CLOCK::GET_CLOCK_HOURS
            new_nat_break.write_text(
                json.dumps(
                    {
                        "schema": "vise.native_map.v1",
                        "build": "1.0.3.0",
                        "natives": [
                            {"hash": "0x0000000000000001", "name": "PLAYER::GET_PLAYER_PED", "rva": "0x01000200"},
                        ],
                    }
                ),
                encoding="utf-8",
            )

            # 1. Non-breaking diff with --json and --fail-on-breaking -> exit 0
            res_ok = run_cli("diff", str(old_nat), str(new_nat_ok), "--json", "--fail-on-breaking")
            self.assertEqual(res_ok.returncode, 0, res_ok.stdout + res_ok.stderr)
            ok_rep = json.loads(res_ok.stdout)
            self.assertEqual(ok_rep["schema"], "vise.profile_diff.v1")
            self.assertEqual(ok_rep["summary"]["added"], 1)
            self.assertEqual(ok_rep["summary"]["rva_shifted"], 2)
            self.assertEqual(ok_rep["summary"]["breaking_changes"], 0)

            # 2. Markdown output + --markdown-out / --json-out
            md_out = root / "diff.md"
            js_out = root / "diff.json"
            res_md = run_cli(
                "diff",
                str(old_nat),
                str(new_nat_ok),
                "--markdown-out",
                str(md_out),
                "--json-out",
                str(js_out),
            )
            self.assertEqual(res_md.returncode, 0, res_md.stdout + res_md.stderr)
            self.assertIn("# VISE Profile Diff Report", res_md.stdout)
            self.assertTrue(md_out.is_file())
            self.assertTrue(js_out.is_file())

            # 3. Breaking diff without --fail-on-breaking -> exit 0; with --fail-on-breaking -> exit 2
            res_brk_soft = run_cli("diff", str(old_nat), str(new_nat_break), "--json")
            self.assertEqual(res_brk_soft.returncode, 0, res_brk_soft.stdout + res_brk_soft.stderr)
            brk_rep = json.loads(res_brk_soft.stdout)
            self.assertEqual(brk_rep["summary"]["removed"], 1)
            self.assertEqual(brk_rep["summary"]["breaking_changes"], 1)

            res_brk_hard = run_cli(
                "diff", str(old_nat), str(new_nat_break), "--json", "--fail-on-breaking"
            )
            self.assertEqual(res_brk_hard.returncode, 2)
            self.assertEqual(json.loads(res_brk_hard.stdout)["summary"]["breaking_changes"], 1)

            # 4. Build profile diff with prologue change -> breaking (exit 2)
            old_prof = root / "p1.json"
            new_prof = root / "p2.json"
            old_prof.write_bytes(sample_profile_bytes())
            p2 = json.loads(sample_profile_bytes().decode("utf-8"))
            p2["build"] = "1.0.3.0"
            p2["hooks"]["script_tick"]["prologue"] = "48 89 5C 24"
            new_prof.write_text(json.dumps(p2), encoding="utf-8")

            res_pdiff = run_cli("diff", str(old_prof), str(new_prof), "--json", "--fail-on-breaking")
            self.assertEqual(res_pdiff.returncode, 2)
            pdiff_rep = json.loads(res_pdiff.stdout)
            self.assertEqual(pdiff_rep["profile_kind"], "vise.profile.v1")
            self.assertGreaterEqual(pdiff_rep["summary"]["breaking_changes"], 1)

            # 5. Missing file and mismatched schema return JSON error cleanly with --json
            res_missing = run_cli("diff", str(root / "nope.json"), str(old_nat), "--json")
            self.assertEqual(res_missing.returncode, 2)
            self.assertIn("not found", json.loads(res_missing.stdout)["error"].lower())

            res_mismatch = run_cli("diff", str(old_nat), str(old_prof), "--json")
            self.assertEqual(res_mismatch.returncode, 1)
            self.assertIn("mismatched", json.loads(res_mismatch.stdout)["error"].lower())

    def _create_full_wave3_runner(self, runner_dir: Path) -> None:
        """Populate a healthy Windows runner folder with bundle metadata, plugins, mods, and scripts."""
        runner_dir.mkdir(parents=True, exist_ok=True)
        (runner_dir / "larp.exe").write_bytes(build_minimal_pe64([]))
        (runner_dir / "xinput1_4.dll").write_bytes(build_minimal_pe64(["XInputGetState"]))
        (runner_dir / "vise_core.dll").write_bytes(build_minimal_pe64(["vise_core_bootstrap"]))
        (runner_dir / "vise-bundle.json").write_text(
            json.dumps(
                {
                    "schema": "vise.bundle_manifest.v1",
                    "version": "0.3.1",
                    "platform": "windows-x64",
                    "target_build": "1.0.2.1",
                    "abi": "1.1",
                    "entry_proxy": "xinput1_4.dll",
                    "core_library": "vise_core.dll",
                    "bundled_plugins": [
                        "plugins/vise-luau.asi",
                        "plugins/vise-menu.asi",
                        "plugins/vise-mnk.asi",
                        "plugins/vise-vfs.asi",
                    ],
                    "preserved_user_files": [
                        "vise.ini",
                        "plugins/vise-menu-settings.json",
                        "plugins/vise-mnk.ini",
                    ],
                },
                indent=2,
            )
            + "\n",
            encoding="utf-8",
        )
        (runner_dir / "vise.ini").write_text(
            "[vise]\ntick_hz = 60\nlog_level = info\nenable_luau_watch = true\nenable_overlay = false\n",
            encoding="utf-8",
        )
        (runner_dir / "profiles").mkdir(parents=True, exist_ok=True)
        (runner_dir / "profiles" / "1.0.2.1.json").write_bytes(sample_profile_bytes())
        (runner_dir / "profiles" / "natives.1.0.2.1.json").write_bytes(sample_natives_bytes())

        plugins_dir = runner_dir / "plugins"
        plugins_dir.mkdir(parents=True, exist_ok=True)
        for pname in ("vise-menu.asi", "vise-vfs.asi", "vise-mnk.asi"):
            (plugins_dir / pname).write_bytes(
                build_minimal_pe64(["vise_plugin_init", "vise_plugin_shutdown"])
            )
        (plugins_dir / "vise-luau.asi").write_bytes(
            build_minimal_pe64(
                ["vise_plugin_init", "vise_plugin_shutdown", "vise_luau_watch_directory"]
            )
        )

        scripts_dir = runner_dir / "scripts"
        scripts_dir.mkdir(parents=True, exist_ok=True)
        (scripts_dir / "vise_trainer.luau").write_text("vise.log('ok')\n", encoding="utf-8")

        (runner_dir / "mods" / "common" / "data").mkdir(parents=True, exist_ok=True)
        (runner_dir / "mods" / "common" / "data" / "handling.meta").write_text(
            "<CHandlingDataMgr/>\n", encoding="utf-8"
        )
        (runner_dir / "mods" / "stream").mkdir(parents=True, exist_ok=True)
        (runner_dir / "mods" / "stream" / "adder.zdr").write_bytes(b"RSC8" + b"\x00" * 28)

    def test_doctor_wave3_healthy_disabled_missing_core_redirect_and_log_errors(self) -> None:
        with tempfile.TemporaryDirectory() as tmp:
            root = Path(tmp)
            # 1. bin/ auto-redirect: <launcher_root>/bin/larp.exe exists while <launcher_root>/larp.exe does not
            launcher_root = root / "CNF-Larp"
            bin_dir = launcher_root / "bin"
            self._create_full_wave3_runner(bin_dir)

            res_ok = run_cli("doctor", str(launcher_root), "--json")
            self.assertEqual(res_ok.returncode, 0, res_ok.stdout + res_ok.stderr)
            rep_ok = json.loads(res_ok.stdout)
            self.assertEqual(rep_ok["schema"], "vise.doctor.v1")
            self.assertEqual(rep_ok["status"], "healthy")
            self.assertTrue(rep_ok["redirected"])
            self.assertEqual(Path(rep_ok["target"]).resolve(), bin_dir.resolve())
            self.assertEqual(rep_ok["runner"]["executables"], ["larp.exe"])
            self.assertTrue(rep_ok["runner"]["present"])
            self.assertEqual(rep_ok["proxy_state"], "active")
            self.assertTrue(rep_ok["bundle"]["present"])
            self.assertTrue(rep_ok["bundle"]["valid"])
            self.assertEqual(rep_ok["bundle"]["version"], "0.3.1")
            self.assertEqual(rep_ok["bundle"]["target_build"], "1.0.2.1")
            self.assertEqual(rep_ok["bundle"]["abi"], "1.1")
            self.assertEqual(rep_ok["mods"]["layer1_count"], 1)
            self.assertEqual(rep_ok["mods"]["layer2_count"], 1)
            self.assertEqual(rep_ok["mods"]["layer2_rsc8_valid"], 1)
            self.assertEqual(rep_ok["mods"]["layer2_non_rsc8"], 0)
            self.assertEqual(len(rep_ok["plugins"]), 4)
            self.assertEqual(len(rep_ok["scripts"]), 1)

            # Plain text output smoke check
            res_txt = run_cli("doctor", str(launcher_root))
            self.assertEqual(res_txt.returncode, 0, res_txt.stdout + res_txt.stderr)
            self.assertIn("Auto-redirected", res_txt.stdout)
            self.assertIn("vise-bundle.json valid", res_txt.stdout)
            self.assertIn("1 Layer 1 override(s), 1 Layer 2 stream asset(s)", res_txt.stdout)

            # 2. Disabled proxy (xinput1_4.dll.off) -> warning (exit 0, proxy_state=disabled)
            (bin_dir / "xinput1_4.dll").rename(bin_dir / "xinput1_4.dll.off")
            res_off = run_cli("doctor", str(launcher_root), "--json")
            self.assertEqual(res_off.returncode, 0, res_off.stdout + res_off.stderr)
            rep_off = json.loads(res_off.stdout)
            self.assertEqual(rep_off["status"], "warnings")
            self.assertEqual(rep_off["proxy_state"], "disabled")
            self.assertTrue(rep_off["runtime_binaries"]["xinput1_4.dll"]["disabled"])
            checks_off = {c["id"]: c for c in rep_off["checks"]}
            self.assertEqual(checks_off["core.xinput_proxy"]["status"], "warn")
            self.assertIn("disabled", checks_off["core.xinput_proxy"]["message"].lower())
            # Restore proxy for next checks
            (bin_dir / "xinput1_4.dll.off").rename(bin_dir / "xinput1_4.dll")

            # 3. vise.log [ERROR] / [WARN] detection -> exit 1
            (bin_dir / "vise.log").write_text(
                "\n".join(
                    [
                        "[INFO] matched target image: build='1.0.2.1' executable='game_scarlett_master.exe' base=0x00007FFB10000000",
                        "[WARN] script-thread inline hook skipped (test warning)",
                        "[ERROR] failed to load plugin 'broken.asi': ABI mismatch",
                    ]
                )
                + "\n",
                encoding="utf-8",
            )
            res_log = run_cli("doctor", str(launcher_root), "--json")
            self.assertEqual(res_log.returncode, 1)
            rep_log = json.loads(res_log.stdout)
            self.assertEqual(rep_log["status"], "unhealthy")
            self.assertEqual(len(rep_log["log"]["errors"]), 1)
            self.assertEqual(len(rep_log["log"]["warnings"]), 1)
            (bin_dir / "vise.log").unlink()

            # 4. Missing vise_core.dll -> exit 1 (unhealthy)
            (bin_dir / "vise_core.dll").unlink()
            res_nocore = run_cli("doctor", str(launcher_root), "--json")
            self.assertEqual(res_nocore.returncode, 1)
            rep_nocore = json.loads(res_nocore.stdout)
            self.assertEqual(rep_nocore["status"], "unhealthy")
            self.assertFalse(rep_nocore["runtime_binaries"]["vise_core.dll"]["exists"])
            checks_nocore = {c["id"]: c for c in rep_nocore["checks"]}
            self.assertEqual(checks_nocore["core.runtime"]["status"], "error")

    def test_mods_subcommand_layer1_layer2_rsc8_and_path_length_limit(self) -> None:
        with tempfile.TemporaryDirectory() as tmp:
            root = Path(tmp)
            launcher_root = root / "RunnerRoot"
            bin_dir = launcher_root / "bin"
            bin_dir.mkdir(parents=True)
            (bin_dir / "larp.exe").write_bytes(b"stub")

            # Layer 1 loose overrides (+ top-level README.txt ignored)
            (bin_dir / "mods").mkdir()
            (bin_dir / "mods" / "README.txt").write_text("readme\n", encoding="utf-8")
            (bin_dir / "mods" / "common" / "data").mkdir(parents=True)
            (bin_dir / "mods" / "common" / "data" / "handling.meta").write_text("<xml/>", encoding="utf-8")
            (bin_dir / "mods" / "Platform" / "Levels").mkdir(parents=True)
            (bin_dir / "mods" / "Platform" / "Levels" / "World.ymap").write_bytes(b"YMAP1234")

            # Layer 2 streaming assets: valid RSC8, invalid magic, ignored README/txt/ini, and >250B UTF-8 path
            stream_dir = bin_dir / "mods" / "stream"
            (stream_dir / "pack").mkdir(parents=True)
            (stream_dir / "README.txt").write_text("ignored\n", encoding="utf-8")
            (stream_dir / "notes.md").write_text("ignored\n", encoding="utf-8")
            (stream_dir / "config.ini").write_text("ignored\n", encoding="utf-8")
            (stream_dir / "adder.zdr").write_bytes(b"RSC8" + b"\x01\x02\x03\x04" * 16)
            (stream_dir / "pack" / "bad_asset.ztd").write_bytes(b"NOPE" + b"\x00" * 12)

            # Construct a cross-platform path > 250 UTF-8 bytes while staying well under Windows 260-char MAX_PATH
            # by using 2-byte UTF-8 characters ('é' = 2 bytes in UTF-8, 1 char in path).
            base_len = len(str(stream_dir).encode("utf-8"))
            needed_bytes = max(1, 260 - base_len)
            long_stem = "é" * ((needed_bytes // 2) + 8)
            long_file = stream_dir / f"{long_stem}.zft"
            long_file.write_bytes(b"RSC8" + b"\xAA" * 12)
            self.assertGreater(len(str(long_file).encode("utf-8")), 250)

            res = run_cli("mods", str(launcher_root), "--json")
            self.assertEqual(res.returncode, 0, res.stdout + res.stderr)
            data = json.loads(res.stdout)
            self.assertEqual(data["schema"], "vise.mods.v1")
            self.assertTrue(data["redirected"])
            self.assertEqual(data["summary"]["layer1_count"], 2)
            self.assertEqual(data["summary"]["layer1_mounts"], ["common", "platform"])
            self.assertEqual(data["summary"]["layer2_count"], 3)
            self.assertEqual(data["summary"]["layer2_rsc8_valid"], 2)
            self.assertEqual(data["summary"]["layer2_non_rsc8"], 1)
            self.assertEqual(data["summary"]["layer2_long_paths"], 1)
            self.assertEqual(data["summary"]["skipped_stream_ignored"], 3)

            l1_vfs = [item["vfs_path"] for item in data["layer1"]]
            self.assertIn("common:/data/handling.meta", l1_vfs)
            self.assertIn("platform:/levels/world.ymap", l1_vfs)
            self.assertTrue(all(not item["vfs_path"].startswith("stream:") for item in data["layer1"]))

            l2_by_rel = {item["rel_path"]: item for item in data["layer2"]}
            self.assertTrue(l2_by_rel["adder.zdr"]["is_rsc8"])
            self.assertEqual(l2_by_rel["adder.zdr"]["magic_hex"], "0x38435352")
            self.assertFalse(l2_by_rel["adder.zdr"]["path_too_long"])

            self.assertFalse(l2_by_rel["pack/bad_asset.ztd"]["is_rsc8"])
            self.assertEqual(l2_by_rel["pack/bad_asset.ztd"]["magic_hex"], "0x45504F4E")

            long_entry = l2_by_rel[f"{long_stem}.zft"]
            self.assertTrue(long_entry["is_rsc8"])
            self.assertTrue(long_entry["path_too_long"])
            self.assertFalse(long_entry["path_ok"])
            self.assertGreater(long_entry["path_bytes"], 250)

            # Plain text output check
            res_txt = run_cli("mods", str(launcher_root))
            self.assertEqual(res_txt.returncode, 0, res_txt.stdout + res_txt.stderr)
            self.assertIn("common:/data/handling.meta", res_txt.stdout)
            self.assertIn("NON-RSC8", res_txt.stdout)
            self.assertIn("PATH>250B", res_txt.stdout)

    def test_toggle_subcommand_roundtrip_and_non_vise_safety_guard(self) -> None:
        with tempfile.TemporaryDirectory() as tmp:
            root = Path(tmp)
            launcher_root = root / "IgnitionRunner"
            bin_dir = launcher_root / "bin"
            bin_dir.mkdir(parents=True)
            (bin_dir / "larp.exe").write_bytes(b"stub")
            proxy_bytes = build_minimal_pe64(["XInputGetState"])
            (bin_dir / "xinput1_4.dll").write_bytes(proxy_bytes)
            (bin_dir / "vise_core.dll").write_bytes(build_minimal_pe64(["vise_core_bootstrap"]))

            # 1. --status -> on (via auto-redirect)
            st1 = run_cli("toggle", str(launcher_root), "--status", "--json")
            self.assertEqual(st1.returncode, 0, st1.stdout + st1.stderr)
            st1_data = json.loads(st1.stdout)
            self.assertEqual(st1_data["schema"], "vise.toggle.v1")
            self.assertTrue(st1_data["redirected"])
            self.assertEqual(st1_data["state"], "on")

            # 2. --off -> renames xinput1_4.dll -> xinput1_4.dll.off
            off1 = run_cli("toggle", str(launcher_root), "--off", "--json")
            self.assertEqual(off1.returncode, 0, off1.stdout + off1.stderr)
            off1_data = json.loads(off1.stdout)
            self.assertEqual(off1_data["state"], "off")
            self.assertTrue(off1_data["changed"])
            self.assertFalse((bin_dir / "xinput1_4.dll").exists())
            self.assertTrue((bin_dir / "xinput1_4.dll.off").is_file())

            # 3. --status -> off; second --off is idempotent (changed=False)
            st2 = run_cli("toggle", str(launcher_root), "--status", "--json")
            self.assertEqual(json.loads(st2.stdout)["state"], "off")
            off2 = run_cli("toggle", str(launcher_root), "--off", "--json")
            self.assertEqual(off2.returncode, 0)
            self.assertFalse(json.loads(off2.stdout)["changed"])

            # 4. --on -> renames xinput1_4.dll.off -> xinput1_4.dll
            on1 = run_cli("toggle", str(launcher_root), "--on", "--json")
            self.assertEqual(on1.returncode, 0, on1.stdout + on1.stderr)
            on1_data = json.loads(on1.stdout)
            self.assertEqual(on1_data["state"], "on")
            self.assertTrue(on1_data["changed"])
            self.assertTrue((bin_dir / "xinput1_4.dll").is_file())
            self.assertFalse((bin_dir / "xinput1_4.dll.off").exists())
            self.assertEqual((bin_dir / "xinput1_4.dll").read_bytes(), proxy_bytes)

            # 5. Conflict guard: both xinput1_4.dll and xinput1_4.dll.off present -> refuses to clobber
            (bin_dir / "xinput1_4.dll.off").write_bytes(proxy_bytes)
            st_conf = run_cli("toggle", str(launcher_root), "--status", "--json")
            self.assertEqual(json.loads(st_conf.stdout)["state"], "conflict")
            on_conf = run_cli("toggle", str(launcher_root), "--on", "--json")
            self.assertEqual(on_conf.returncode, 2)
            self.assertIn("clobber", json.loads(on_conf.stdout)["error"].lower())

            # 6. Safety guard: non-VISE xinput1_4.dll when vise_core.dll is absent -> refuses to touch it
            non_vise_dir = root / "OtherModRunner"
            non_vise_dir.mkdir()
            third_party = b"THIRD_PARTY_XINPUT_DO_NOT_TOUCH"
            (non_vise_dir / "xinput1_4.dll").write_bytes(third_party)

            st_nv = run_cli("toggle", str(non_vise_dir), "--status", "--json")
            self.assertEqual(st_nv.returncode, 0)
            self.assertEqual(json.loads(st_nv.stdout)["state"], "non_vise")

            off_nv = run_cli("toggle", str(non_vise_dir), "--off", "--json")
            self.assertEqual(off_nv.returncode, 2)
            self.assertIn("vise_core.dll", json.loads(off_nv.stdout)["error"])
            self.assertEqual((non_vise_dir / "xinput1_4.dll").read_bytes(), third_party)
            self.assertFalse((non_vise_dir / "xinput1_4.dll.off").exists())

            on_nv = run_cli("toggle", str(non_vise_dir), "--on", "--json")
            self.assertEqual(on_nv.returncode, 2)
            self.assertIn("vise_core.dll", json.loads(on_nv.stdout)["error"])
            self.assertEqual((non_vise_dir / "xinput1_4.dll").read_bytes(), third_party)

    def test_mnk_subcommand_defaults_roundtrip_and_clamping(self) -> None:
        with tempfile.TemporaryDirectory() as tmp:
            root = Path(tmp)
            launcher_root = root / "MnkRunner"
            bin_dir = launcher_root / "bin"
            bin_dir.mkdir(parents=True)
            (bin_dir / "larp.exe").write_bytes(b"stub")
            ini_path = bin_dir / "plugins" / "vise-mnk.ini"

            # 1. Read defaults without creating vise-mnk.ini
            res_def = run_cli("mnk", str(launcher_root), "--json")
            self.assertEqual(res_def.returncode, 0, res_def.stdout + res_def.stderr)
            d_def = json.loads(res_def.stdout)
            self.assertEqual(d_def["schema"], "vise.mnk.v1")
            self.assertTrue(d_def["redirected"])
            self.assertFalse(d_def["file_exists"])
            self.assertFalse(d_def["updated"])
            self.assertFalse(ini_path.exists())
            self.assertTrue(d_def["config"]["enabled"])
            self.assertAlmostEqual(d_def["config"]["sensitivity"], 1.00)
            self.assertAlmostEqual(d_def["config"]["aim_sens_mult"], 0.60)
            self.assertAlmostEqual(d_def["config"]["deadzone_comp"], 0.14)
            self.assertFalse(d_def["config"]["invert_y"])

            # 2. Write valid settings and verify file content + read round-trip
            res_wr = run_cli(
                "mnk",
                str(launcher_root),
                "--disable",
                "--sens",
                "2.25",
                "--aim-sens",
                "0.85",
                "--deadzone",
                "0.20",
                "--invert-y",
                "true",
                "--json",
            )
            self.assertEqual(res_wr.returncode, 0, res_wr.stdout + res_wr.stderr)
            d_wr = json.loads(res_wr.stdout)
            self.assertTrue(d_wr["file_exists"])
            self.assertTrue(d_wr["updated"])
            self.assertEqual(d_wr["clamped"], [])
            self.assertTrue(ini_path.is_file())
            ini_text = ini_path.read_text(encoding="utf-8")
            self.assertIn("[vise-mnk]", ini_text)
            self.assertIn("enabled = 0", ini_text)
            self.assertIn("sensitivity = 2.25", ini_text)
            self.assertIn("aim_sens_mult = 0.85", ini_text)
            self.assertIn("deadzone_comp = 0.20", ini_text)
            self.assertIn("invert_y = 1", ini_text)

            # Read back via mnk (no write flags)
            res_rd = run_cli("mnk", str(launcher_root), "--json")
            self.assertEqual(res_rd.returncode, 0, res_rd.stdout + res_rd.stderr)
            d_rd = json.loads(res_rd.stdout)
            self.assertTrue(d_rd["file_exists"])
            self.assertFalse(d_rd["updated"])
            self.assertFalse(d_rd["config"]["enabled"])
            self.assertAlmostEqual(d_rd["config"]["sensitivity"], 2.25)
            self.assertAlmostEqual(d_rd["config"]["aim_sens_mult"], 0.85)
            self.assertAlmostEqual(d_rd["config"]["deadzone_comp"], 0.20)
            self.assertTrue(d_rd["config"]["invert_y"])

            # Partial update preserves existing float values
            res_part = run_cli("mnk", str(launcher_root), "--enable", "--invert-y", "false", "--json")
            self.assertEqual(res_part.returncode, 0, res_part.stdout + res_part.stderr)
            d_part = json.loads(res_part.stdout)
            self.assertTrue(d_part["config"]["enabled"])
            self.assertFalse(d_part["config"]["invert_y"])
            self.assertAlmostEqual(d_part["config"]["sensitivity"], 2.25)

            # 3. Range clamping (upper bounds)
            res_hi = run_cli(
                "mnk",
                str(launcher_root),
                "--sens",
                "99.0",
                "--aim-sens",
                "5.5",
                "--deadzone",
                "1.5",
                "--json",
            )
            self.assertEqual(res_hi.returncode, 0, res_hi.stdout + res_hi.stderr)
            d_hi = json.loads(res_hi.stdout)
            self.assertAlmostEqual(d_hi["config"]["sensitivity"], 5.00)
            self.assertAlmostEqual(d_hi["config"]["aim_sens_mult"], 1.50)
            self.assertAlmostEqual(d_hi["config"]["deadzone_comp"], 0.35)
            self.assertEqual(len(d_hi["clamped"]), 3)

            # 4. Range clamping (lower bounds) + plain text output check
            res_lo = run_cli(
                "mnk",
                str(launcher_root),
                "--sens",
                "0.01",
                "--aim-sens",
                "-1.0",
                "--deadzone",
                "-0.25",
            )
            self.assertEqual(res_lo.returncode, 0, res_lo.stdout + res_lo.stderr)
            self.assertIn("[CLAMPED] sensitivity", res_lo.stdout)
            self.assertIn("sensitivity         : 0.10", res_lo.stdout)
            self.assertIn("aim_sens_mult       : 0.15", res_lo.stdout)
            self.assertIn("deadzone_comp       : 0.00", res_lo.stdout)

    def test_doctor_validates_mnk_ini_and_menu_settings_json(self) -> None:
        with tempfile.TemporaryDirectory() as tmp:
            root = Path(tmp)
            win_zip = root / "win.zip"
            self._create_windows_bundle_zip(win_zip)
            target = root / "runner"
            self.assertEqual(
                run_cli("install", "--target", str(target), "--bundle", str(win_zip)).returncode,
                0,
            )

            # 1. Valid vise-mnk.ini + valid vise-menu-settings.json -> HEALTHY
            (target / "plugins" / "vise-mnk.ini").write_text(
                "[vise-mnk]\nenabled = 1\nsensitivity = 1.50\naim_sens_mult = 0.70\ndeadzone_comp = 0.15\n",
                encoding="utf-8",
            )
            (target / "plugins" / "vise-menu-settings.json").write_text(
                json.dumps({"schema": "vise.menu.settings.v1", "ui_scale": 1.0}) + "\n",
                encoding="utf-8",
            )
            res_ok = run_cli("doctor", "--target", str(target), "--json")
            self.assertEqual(res_ok.returncode, 0, res_ok.stdout + res_ok.stderr)
            rep_ok = json.loads(res_ok.stdout)
            self.assertEqual(rep_ok["status"], "healthy")
            self.assertTrue(rep_ok["plugin_configs"]["vise_mnk_ini"]["ok"])
            self.assertTrue(rep_ok["plugin_configs"]["vise_menu_settings_json"]["ok"])

            # 2. Clamped MnK value + unknown key + corrupt menu settings JSON -> WARNINGS
            (target / "plugins" / "vise-mnk.ini").write_text(
                "[vise-mnk]\nsensitivity = 9.99\nbogus_opt = 1\n",
                encoding="utf-8",
            )
            (target / "plugins" / "vise-menu-settings.json").write_text(
                "{broken json",
                encoding="utf-8",
            )
            res_warn = run_cli("doctor", "--target", str(target), "--json")
            self.assertEqual(res_warn.returncode, 0, res_warn.stdout + res_warn.stderr)
            rep_warn = json.loads(res_warn.stdout)
            self.assertEqual(rep_warn["status"], "warnings")
            self.assertEqual(len(rep_warn["plugin_configs"]["vise_mnk_ini"]["clamped"]), 1)
            self.assertEqual(len(rep_warn["plugin_configs"]["vise_mnk_ini"]["warnings"]), 1)
            self.assertFalse(rep_warn["plugin_configs"]["vise_menu_settings_json"]["ok"])

            # 3. Invalid non-numeric MnK value -> UNHEALTHY
            (target / "plugins" / "vise-mnk.ini").write_text(
                "[vise-mnk]\nsensitivity = notanumber\n",
                encoding="utf-8",
            )
            res_err = run_cli("doctor", "--target", str(target), "--json")
            self.assertEqual(res_err.returncode, 1)
            rep_err = json.loads(res_err.stdout)
            self.assertEqual(rep_err["status"], "unhealthy")
            self.assertFalse(rep_err["plugin_configs"]["vise_mnk_ini"]["ok"])

    def test_doctor_v031_legacy_demos_script_context_and_log_health(self) -> None:
        with tempfile.TemporaryDirectory() as tmp:
            root = Path(tmp)
            win_zip = root / "win.zip"
            self._create_windows_bundle_zip(win_zip)
            target = root / "runner"
            self.assertEqual(
                run_cli("install", "--target", str(target), "--bundle", str(win_zip)).returncode,
                0,
            )

            # Clean runner, no vise.log yet: new checks are ok and non-fatal.
            res_clean = run_cli("doctor", "--target", str(target), "--json")
            self.assertEqual(res_clean.returncode, 0, res_clean.stdout + res_clean.stderr)
            clean = json.loads(res_clean.stdout)
            self.assertEqual(clean["status"], "healthy")
            clean_checks = {c["id"]: c for c in clean["checks"]}
            self.assertEqual(clean_checks["runtime.legacy_demos"]["status"], "ok")
            self.assertEqual(clean_checks["profiles.script_context"]["status"], "ok")
            self.assertEqual(clean_checks["log.runtime_health"]["status"], "ok")
            self.assertIn("not launched", clean_checks["log.runtime_health"]["message"])
            self.assertFalse(clean["log"]["exists"])
            self.assertEqual(clean["log"]["runtime_faults"]["fault_count"], 0)

            # Stale pre-v0.3.1 profile: JSON parses, hooks.script_context missing.
            stale = json.loads((target / "profiles" / "1.0.2.1.json").read_text(encoding="utf-8"))
            del stale["hooks"]["script_context"]
            (target / "profiles" / "1.0.2.1.json").write_text(
                json.dumps(stale, indent=2) + "\n", encoding="utf-8"
            )
            (target / "scripts" / "reminder.luau").write_text(
                "while true do vise.log('tick') end\n", encoding="utf-8"
            )
            (target / "plugins" / "hello.asi").write_bytes(
                build_minimal_pe64(["vise_plugin_init", "vise_plugin_shutdown"])
            )
            (target / "vise.log").write_text(
                "[INFO] matched target image: build='1.0.2.1' executable='game_scarlett_master.exe' base=0x1000\n"
                "[INFO] loaded default profile settings\n",
                encoding="utf-8",
            )

            res_warn = run_cli("doctor", "--target", str(target), "--json")
            self.assertEqual(res_warn.returncode, 0, res_warn.stdout + res_warn.stderr)
            warned = json.loads(res_warn.stdout)
            self.assertEqual(warned["status"], "warnings")
            warn_checks = {c["id"]: c for c in warned["checks"]}
            self.assertEqual(warn_checks["profiles.script_context"]["status"], "warn")
            self.assertIn("pre-v0.3.1", warn_checks["profiles.script_context"]["message"])
            self.assertIn("Install-VISE.cmd", warn_checks["profiles.script_context"]["fix"])
            self.assertEqual(warn_checks["runtime.legacy_demos"]["status"], "warn")
            self.assertIn("reminder.luau", warn_checks["runtime.legacy_demos"]["message"])
            self.assertIn("hello.asi", warn_checks["runtime.legacy_demos"]["message"])
            self.assertIn("stutter", warn_checks["runtime.legacy_demos"]["message"])
            self.assertIn("toggle", warn_checks["runtime.legacy_demos"]["fix"])
            self.assertEqual(warn_checks["log.runtime_health"]["status"], "ok")

            res_plain = run_cli("doctor", "--target", str(target))
            self.assertEqual(res_plain.returncode, 0, res_plain.stderr)
            self.assertIn("WARN", res_plain.stdout)
            self.assertIn("script_context", res_plain.stdout)
            self.assertIn("reminder.luau", res_plain.stdout)

            # Restore a fresh locate-based profile (PR #17 format) and remove demos, then plant
            # a long log whose only in-tail fault is past the 64 KiB window plus a replaced bad byte.
            fresh = json.loads(sample_profile_bytes().decode("utf-8"))
            fresh["hooks"]["script_context"] = {
                "locate": [{"name": "function", "scan": "56 48 83 EC 30"}]
            }
            (target / "profiles" / "1.0.2.1.json").write_text(
                json.dumps(fresh, indent=2) + "\n", encoding="utf-8"
            )
            (target / "scripts" / "reminder.luau").unlink()
            (target / "plugins" / "hello.asi").unlink()
            filler = ("[INFO] idle frame\n" * 4000).encode("utf-8")
            payload = (
                b"ancient fault outside the tail window\n"
                + filler
                + b"\xff"
                + b"[INFO] unhandled exception in script VM\n"
                + b"SEH fault while ticking\n"
            )
            self.assertGreater(len(payload), 64 * 1024)
            (target / "vise.log").write_bytes(payload)

            res_faults = run_cli("doctor", "--target", str(target), "--json")
            self.assertEqual(res_faults.returncode, 0, res_faults.stdout + res_faults.stderr)
            faulted = json.loads(res_faults.stdout)
            fault_checks = {c["id"]: c for c in faulted["checks"]}
            self.assertEqual(fault_checks["runtime.legacy_demos"]["status"], "ok")
            self.assertEqual(fault_checks["profiles.script_context"]["status"], "ok")
            self.assertEqual(fault_checks["log.runtime_health"]["status"], "warn")
            self.assertEqual(faulted["log"]["runtime_faults"]["fault_count"], 2)
            self.assertIn("SEH fault", fault_checks["log.runtime_health"]["message"])
            self.assertNotIn("ancient fault", fault_checks["log.runtime_health"]["message"])
            self.assertEqual(faulted["status"], "warnings")


    def test_doctor_deep_vise_ini_validation_sections_duplicates_types_and_bounds(self) -> None:
        with tempfile.TemporaryDirectory() as tmp:
            root = Path(tmp).resolve()
            win_zip = root / "win.zip"
            self._create_windows_bundle_zip(win_zip)
            target = root / "runner"
            self.assertEqual(
                run_cli("install", "--target", str(target), "--bundle", str(win_zip)).returncode,
                0,
            )

            # 1. Duplicate keys (case-insensitive) warn without failing exit code when values are valid.
            (target / "vise.ini").write_text(
                "[vise]\n"
                "tick_hz = 60\n"
                "TICK_HZ = 120\n"
                "poll_interval_ms = 25\n"
                "enable_plugin_watch = 1\n"
                "enable_overlay = false\n",
                encoding="utf-8",
            )
            res_dup = run_cli("doctor", "--target", str(target), "--json")
            self.assertEqual(res_dup.returncode, 0, res_dup.stdout + res_dup.stderr)
            rep_dup = json.loads(res_dup.stdout)
            self.assertEqual(rep_dup["status"], "warnings")
            self.assertEqual(len(rep_dup["config"]["duplicate_keys"]), 1)
            cfg_chk = next(c for c in rep_dup["checks"] if c["id"] == "config.vise_ini")
            self.assertIn("enable_plugin_watch=true", cfg_chk["message"])
            dup_chk = next(c for c in rep_dup["checks"] if c["id"] == "config.vise_ini.duplicate_key.tick_hz")
            self.assertEqual(dup_chk["severity"], "warn")
            self.assertEqual(dup_chk["status"], "warn")
            self.assertEqual(dup_chk["path"], str(target / "vise.ini"))
            self.assertIn("duplicate", dup_chk["message"].lower())
            self.assertTrue(dup_chk["fix"])

            # 2. Unknown section, unknown keys with typo suggestions, invalid types, and out-of-range bounds.
            (target / "vise.ini").write_text(
                "[runtime]\n"
                "tick_rate = 60\n"
                "max_script_bytes = 65536\n"
                "instruction_limit = 500000\n"
                "[vise]\n"
                "tick_hz = fast\n"
                "poll_interval_ms = 2\n"
                "log_level = verbose\n"
                "enable_overlay = maybe\n"
                "enable_plugin_watch = maybe\n"
                "max_source_bytes = 2048\n"
                "max_storage_bytes = huge\n",
                encoding="utf-8",
            )
            res_bad = run_cli("doctor", "--target", str(target), "--json")
            self.assertEqual(res_bad.returncode, 1)
            rep_bad = json.loads(res_bad.stdout)
            self.assertEqual(rep_bad["status"], "unhealthy")
            self.assertFalse(rep_bad["config"]["ok"])
            ini_checks = [c for c in rep_bad["checks"] if c["id"] == "config.vise_ini"]
            self.assertGreaterEqual(len(ini_checks), 10)
            for chk in ini_checks:
                self.assertEqual(chk["severity"], "error")
                self.assertEqual(chk["path"], str(target / "vise.ini"))
                self.assertTrue(chk["fix"])

            combined_fixes = "\n".join(c["fix"] for c in ini_checks)
            combined_msgs = "\n".join(c["message"] for c in ini_checks)
            self.assertIn("unsupported section '[runtime]'", combined_msgs)
            self.assertIn("[luau]", combined_fixes)
            self.assertIn("tick_hz", combined_fixes)
            self.assertIn("max_source_bytes", combined_fixes)
            self.assertIn("instruction_limit", combined_msgs)
            self.assertIn("invalid integer for tick_hz", combined_msgs)
            self.assertIn("poll_interval_ms=2 is out of range [5, 1000]", combined_msgs)
            self.assertIn("invalid log_level", combined_msgs)
            self.assertIn("invalid boolean for enable_overlay", combined_msgs)
            self.assertIn("invalid boolean for enable_plugin_watch", combined_msgs)
            self.assertIn("invalid integer for max_storage_bytes", combined_msgs)

            # 3. Embedded NUL byte rejected like core_config.cpp.
            (target / "vise.ini").write_bytes(b"[vise]\ntick_hz = 60\x00\n")
            res_nul = run_cli("doctor", "--target", str(target), "--json")
            self.assertEqual(res_nul.returncode, 1)
            rep_nul = json.loads(res_nul.stdout)
            nul_chk = next(c for c in rep_nul["checks"] if c["id"] == "config.vise_ini")
            self.assertEqual(nul_chk["severity"], "error")
            self.assertIn("NUL", nul_chk["message"])
            self.assertEqual(nul_chk["path"], str(target / "vise.ini"))
            self.assertTrue(nul_chk["fix"])

    def test_doctor_plugin_conflicts_broken_symlinks_and_zero_byte_binaries(self) -> None:
        with tempfile.TemporaryDirectory() as tmp:
            root = Path(tmp).resolve()
            win_zip = root / "win.zip"
            self._create_windows_bundle_zip(win_zip)
            target = root / "runner"
            self.assertEqual(
                run_cli("install", "--target", str(target), "--bundle", str(win_zip)).returncode,
                0,
            )

            plugins_dir = target / "plugins"
            disabled_dir = plugins_dir / ".disabled"
            disabled_dir.mkdir(exist_ok=True)

            valid_pe = build_minimal_pe64(["vise_plugin_init", "vise_plugin_shutdown"])
            valid_elf = build_minimal_elf64(["vise_plugin_init", "vise_plugin_shutdown"])

            # Case-insensitive colliding .asi basenames (same extension -> error)
            (plugins_dir / "MyMod.asi").write_bytes(valid_pe)
            (plugins_dir / "mymod.asi").write_bytes(valid_pe)
            case_sensitive_fs = (
                sum(1 for p in plugins_dir.iterdir() if p.name.lower() == "mymod.asi") == 2
            )

            # Cross-extension basename collision (.asi + .so -> warn)
            (plugins_dir / "crossmod.asi").write_bytes(valid_pe)
            (plugins_dir / "crossmod.so").write_bytes(valid_elf)

            # Enabled + disabled duplicate name collision (warn)
            (disabled_dir / "vise-menu.asi").write_bytes(valid_pe)

            # Zero-byte active & disabled plugin binaries
            (plugins_dir / "empty_mod.asi").write_bytes(b"")
            (disabled_dir / "empty_disabled.asi").write_bytes(b"")

            # Broken symlinks in plugins/ (error) and plugins/.disabled/ (warn)
            symlinks_supported = True
            try:
                os.symlink(str(root / "nonexistent_plugin.asi"), plugins_dir / "dead_link.asi")
                os.symlink(str(root / "nonexistent_disabled.asi"), disabled_dir / "dead_disabled.asi")
            except OSError:
                symlinks_supported = False

            res = run_cli("doctor", "--target", str(target), "--json")
            self.assertEqual(res.returncode, 1)
            report = json.loads(res.stdout)
            checks = {c["id"]: c for c in report["checks"]}

            # Case-insensitive same-extension collision
            if case_sensitive_fs:
                self.assertEqual(checks["plugins.conflict.basename.mymod"]["severity"], "error")
                self.assertEqual(checks["plugins.conflict.basename.mymod"]["path"], str(plugins_dir))
                self.assertIn("MyMod.asi", checks["plugins.conflict.basename.mymod"]["message"])
                self.assertIn("mymod.asi", checks["plugins.conflict.basename.mymod"]["message"])
                self.assertTrue(checks["plugins.conflict.basename.mymod"]["fix"])

            # Cross-extension basename collision
            self.assertEqual(checks["plugins.conflict.basename.crossmod"]["severity"], "warn")
            self.assertEqual(checks["plugins.conflict.basename.crossmod"]["path"], str(plugins_dir))
            self.assertTrue(checks["plugins.conflict.basename.crossmod"]["fix"])

            # Enabled + disabled collision
            self.assertEqual(checks["plugins.conflict.enabled_disabled.vise-menu.asi"]["severity"], "warn")
            self.assertEqual(
                checks["plugins.conflict.enabled_disabled.vise-menu.asi"]["path"],
                str(disabled_dir / "vise-menu.asi"),
            )
            self.assertTrue(checks["plugins.conflict.enabled_disabled.vise-menu.asi"]["fix"])

            # Zero-byte binaries
            self.assertEqual(checks["plugins.zero_byte.empty_mod.asi"]["severity"], "error")
            self.assertEqual(checks["plugins.zero_byte.empty_mod.asi"]["path"], str(plugins_dir / "empty_mod.asi"))
            self.assertTrue(checks["plugins.zero_byte.empty_mod.asi"]["fix"])
            self.assertEqual(checks["plugins.zero_byte.disabled.empty_disabled.asi"]["severity"], "warn")
            self.assertEqual(
                checks["plugins.zero_byte.disabled.empty_disabled.asi"]["path"],
                str(disabled_dir / "empty_disabled.asi"),
            )

            # Broken symlinks
            if symlinks_supported:
                self.assertEqual(checks["plugins.broken_symlink.dead_link.asi"]["severity"], "error")
                self.assertEqual(
                    checks["plugins.broken_symlink.dead_link.asi"]["path"],
                    str(plugins_dir / "dead_link.asi"),
                )
                self.assertTrue(checks["plugins.broken_symlink.dead_link.asi"]["fix"])
                self.assertEqual(checks["plugins.broken_symlink.disabled.dead_disabled.asi"]["severity"], "warn")

            # Structured plugins_layout summary
            layout = report["plugins_layout"]
            if symlinks_supported:
                self.assertEqual(len(layout["broken_symlinks"]), 2)
            self.assertEqual(len(layout["zero_byte_plugins"]), 2)
            self.assertEqual(len(layout["basename_conflicts"]), 2 if case_sensitive_fs else 1)
            self.assertEqual(len(layout["enabled_disabled_conflicts"]), 1)

    def test_doctor_traces_nested_require_failures_and_ignores_literal_examples(self) -> None:
        with tempfile.TemporaryDirectory() as tmp:
            root = Path(tmp)
            bundle = root / "win.zip"
            self._create_windows_bundle_zip(bundle)
            target = root / "runner"
            self.assertEqual(run_cli("install", "--target", str(target), "--bundle", str(bundle)).returncode, 0)
            scripts = target / "scripts"
            lib = scripts / "lib"
            (lib / "nested").mkdir(parents=True, exist_ok=True)
            (scripts / "consumer.luau").write_text(
                """local title = 'require("fake")'
local example = [=[require("example")]=]
local description = `require("description")`
obj:require("method")
local api = require( --[[ shared API ]] "api")
""", encoding="utf-8")
            (lib / "api.luau").write_text("return require 'nested/item'", encoding="utf-8")
            leaf = lib / "nested/item.luau"
            leaf.write_text("-- hello\nreturn require('absent')", encoding="utf-8")

            def diagnose():
                result = run_cli("doctor", "--target", str(target), "--json")
                report = json.loads(result.stdout)
                entry = next(s for s in report["scripts"] if s["name"] == "consumer.luau")
                return result.returncode, entry["broken_requires"], report["checks"]

            rc, errors, checks = diagnose()
            self.assertEqual(rc, 1)
            self.assertEqual(len(errors), 1)
            self.assertEqual(errors[0]["target"], "absent")
            self.assertEqual(errors[0]["line"], 2)
            self.assertEqual(errors[0]["chain"], ["api", "nested/item"])
            check = next(c for c in checks if c["id"] == "script.consumer.luau.require")
            self.assertIn("lib/nested/item.luau", check["message"])
            leaf.write_text("return require('api')", encoding="utf-8")
            rc, errors, _ = diagnose()
            self.assertEqual(rc, 1)
            self.assertIn("circular", errors[0]["reason"])
            leaf.write_text("return {}", encoding="utf-8")
            rc, errors, _ = diagnose()
            self.assertEqual((rc, errors), (0, []))

            # api and nested/item consume two of the sixteen nesting slots.
            leaf.write_text("return require('m1')", encoding="utf-8")
            for idx in range(1, 16):
                (lib / f"m{idx}.luau").write_text(
                    f"return require('m{idx + 1}')" if idx < 15 else "return {}", encoding="utf-8")
            rc, errors, _ = diagnose()
            self.assertEqual(rc, 1)
            self.assertEqual(errors[0]["target"], "m15")
            self.assertIn("16", errors[0]["reason"])
            (lib / "m14.luau").write_text("return {}", encoding="utf-8")
            self.assertEqual(diagnose()[:2], (0, []))

    def test_doctor_luau_script_health_oversized_broken_require_and_symlinks(self) -> None:
        with tempfile.TemporaryDirectory() as tmp:
            root = Path(tmp).resolve()
            win_zip = root / "win.zip"
            self._create_windows_bundle_zip(win_zip)
            target = root / "runner"
            self.assertEqual(
                run_cli("install", "--target", str(target), "--bundle", str(win_zip)).returncode,
                0,
            )

            scripts_dir = target / "scripts"
            lib_dir = scripts_dir / "lib"
            lib_dir.mkdir(parents=True, exist_ok=True)
            (lib_dir / "good_helper.luau").write_text("return { ok = true }\n", encoding="utf-8")

            # Valid require() + commented-out require() should produce zero require errors.
            (scripts_dir / "clean_req.luau").write_text(
                '-- local nope = require("commented_missing")\n'
                '--[[ local also_nope = require("block_comment_missing") ]]\n'
                'local H = require("good_helper")\n'
                'vise.log(tostring(H.ok))\n',
                encoding="utf-8",
            )

            # Oversized script exceeding 262,144 B watcher cap.
            (scripts_dir / "oversized_script.luau").write_text(
                "-- " + ("X" * 270000) + "\nvise.log('big')\n",
                encoding="utf-8",
            )

            # Broken local require() targets (missing module + unsafe traversal).
            (scripts_dir / "broken_req.luau").write_text(
                'local A = require("does_not_exist")\n'
                'local B = require("../escape")\n',
                encoding="utf-8",
            )

            # Valid symlinked script (DirectoryWatch skips symlinks -> warn) and broken symlink (-> error).
            external_script = root / "external_mod.luau"
            external_script.write_text("vise.log('ext')\n", encoding="utf-8")
            symlinks_supported = True
            try:
                os.symlink(str(external_script), scripts_dir / "linked_mod.luau")
                os.symlink(str(root / "missing_script.luau"), scripts_dir / "dead_link.luau")
            except OSError:
                symlinks_supported = False

            res = run_cli("doctor", "--target", str(target), "--json")
            self.assertEqual(res.returncode, 1)
            report = json.loads(res.stdout)
            checks = {c["id"]: c for c in report["checks"]}

            # Clean script with valid require() and commented require() has no require error.
            self.assertNotIn("script.clean_req.luau.require", checks)

            # Oversized script flagged with path and fix hint.
            oversized_chk = checks["script.oversized_script.luau"]
            self.assertEqual(oversized_chk["severity"], "warn")
            self.assertEqual(oversized_chk["path"], str(scripts_dir / "oversized_script.luau"))
            self.assertIn("262144", oversized_chk["message"])
            self.assertTrue(oversized_chk["fix"])

            # Broken local require() targets flagged as error with path and fix hint.
            req_chk = checks["script.broken_req.luau.require"]
            self.assertEqual(req_chk["severity"], "error")
            self.assertEqual(req_chk["path"], str(scripts_dir / "broken_req.luau"))
            self.assertIn("does_not_exist", req_chk["message"])
            self.assertIn("../escape", req_chk["message"])
            self.assertTrue(req_chk["fix"])
            broken_script_rec = next(s for s in report["scripts"] if s["name"] == "broken_req.luau")
            self.assertEqual(len(broken_script_rec["broken_requires"]), 2)

            if symlinks_supported:
                # Symlinked scripts flagged accurately.
                sym_chk = checks["script.linked_mod.luau.symlink"]
                self.assertEqual(sym_chk["severity"], "warn")
                self.assertEqual(sym_chk["path"], str(scripts_dir / "linked_mod.luau"))
                self.assertIn("DirectoryWatch", sym_chk["message"])
                self.assertTrue(sym_chk["fix"])

                dead_sym_chk = checks["script.dead_link.luau.symlink"]
                self.assertEqual(dead_sym_chk["severity"], "error")
                self.assertEqual(dead_sym_chk["path"], str(scripts_dir / "dead_link.luau"))
                self.assertTrue(dead_sym_chk["fix"])

                # Symlinked scripts/ directory itself flagged as error.
                real_scripts = root / "real_scripts_dir"
                real_scripts.mkdir()
                shutil.rmtree(scripts_dir)
                os.symlink(str(real_scripts), scripts_dir)
                res_dir_sym = run_cli("doctor", "--target", str(target), "--json")
                self.assertEqual(res_dir_sym.returncode, 1)
                rep_dir_sym = json.loads(res_dir_sym.stdout)
                dir_sym_checks = {c["id"]: c for c in rep_dir_sym["checks"]}
                self.assertEqual(dir_sym_checks["scripts.dir_symlink"]["severity"], "error")
                self.assertEqual(dir_sym_checks["scripts.dir_symlink"]["path"], str(scripts_dir))
                self.assertTrue(dir_sym_checks["scripts.dir_symlink"]["fix"])

    def test_doctor_json_checks_always_include_severity_and_actionable_fixes(self) -> None:
        with tempfile.TemporaryDirectory() as tmp:
            root = Path(tmp)
            win_zip = root / "win.zip"
            self._create_windows_bundle_zip(win_zip)
            target = root / "runner"
            self.assertEqual(
                run_cli("install", "--target", str(target), "--bundle", str(win_zip)).returncode,
                0,
            )
            res = run_cli("doctor", "--target", str(target), "--json")
            self.assertEqual(res.returncode, 0, res.stdout + res.stderr)
            report = json.loads(res.stdout)
            self.assertTrue(report["checks"])
            for chk in report["checks"]:
                self.assertIn(chk["severity"], ("ok", "warn", "error"))
                self.assertEqual(chk["severity"], chk["status"])
                self.assertTrue(chk["id"])
                self.assertTrue(chk["message"])
                if chk["severity"] != "ok":
                    self.assertTrue(chk.get("fix"), f"missing fix hint on {chk['id']}")

    def test_install_refuses_symlinks_on_targets_manifest_backup_and_dry_run(self) -> None:
        if not hasattr(os, "symlink"):
            self.skipTest("os.symlink not supported on this platform")
        with tempfile.TemporaryDirectory() as tmp:
            root = Path(tmp)
            win_zip = root / "win.zip"
            self._create_windows_bundle_zip(win_zip)

            outside_manifest = root / "outside_manifest.txt"
            outside_manifest.write_text("KEEP-MANIFEST", encoding="utf-8")
            outside_bak = root / "outside_bak.bin"
            outside_ini = root / "outside_ini.txt"
            outside_ini.write_text("KEEP-INI", encoding="utf-8")

            # 1. Symlinked manifest must fail in both --dry-run and real install without touching outside file.
            t1 = root / "runner_manifest_sym"
            t1.mkdir()
            try:
                os.symlink(str(outside_manifest), t1 / ".vise-manage-manifest.json")
            except (OSError, NotImplementedError):
                self.skipTest("symlinks unavailable without elevated privileges on this platform")
            for extra in (["--dry-run"], []):
                res = run_cli("install", "--target", str(t1), "--bundle", str(win_zip), *extra, "--json")
                self.assertEqual(res.returncode, 2, res.stdout + res.stderr)
                self.assertIn("symlink", json.loads(res.stdout)["error"].lower())
                self.assertEqual(outside_manifest.read_text(encoding="utf-8"), "KEEP-MANIFEST")

            # 2. Symlinked vise.ini must be refused.
            t2 = root / "runner_ini_sym"
            t2.mkdir()
            os.symlink(str(outside_ini), t2 / "vise.ini")
            res2 = run_cli("install", "--target", str(t2), "--bundle", str(win_zip), "--force-config", "--json")
            self.assertEqual(res2.returncode, 2, res2.stdout + res2.stderr)
            self.assertIn("symlink", json.loads(res2.stdout)["error"].lower())
            self.assertEqual(outside_ini.read_text(encoding="utf-8"), "KEEP-INI")

            # 3. Symlinked plugins/ directory must be refused (even in --dry-run).
            t3 = root / "runner_plugins_sym"
            t3.mkdir()
            ext_plugins = root / "ext_plugins"
            ext_plugins.mkdir()
            os.symlink(str(ext_plugins), t3 / "plugins")
            res3 = run_cli("install", "--target", str(t3), "--bundle", str(win_zip), "--dry-run", "--json")
            self.assertEqual(res3.returncode, 2, res3.stdout + res3.stderr)
            self.assertIn("symlink", json.loads(res3.stdout)["error"].lower())

            # 4. Dangling symlink at xinput1_4.dll.pre-vise.bak must be refused and not create outside file.
            t4 = root / "runner_bak_sym"
            t4.mkdir()
            (t4 / "xinput1_4.dll").write_bytes(b"THIRD-PARTY-XINPUT")
            os.symlink(str(outside_bak), t4 / "xinput1_4.dll.pre-vise.bak")
            res4 = run_cli("install", "--target", str(t4), "--bundle", str(win_zip), "--json")
            self.assertEqual(res4.returncode, 2, res4.stdout + res4.stderr)
            self.assertIn("symlink", json.loads(res4.stdout)["error"].lower())
            self.assertFalse(outside_bak.exists())

    def test_install_windows_uppercase_core_and_xinput_preserve_backup_guard(self) -> None:
        with tempfile.TemporaryDirectory() as tmp:
            root = Path(tmp)
            bundle_zip = root / "upper_win.zip"
            with zipfile.ZipFile(bundle_zip, "w") as zf:
                zf.writestr("VISE_CORE.DLL", build_minimal_pe64(["vise_core_bootstrap"]))
                zf.writestr("XINPUT1_4.DLL", build_minimal_pe64(["XInputGetState"]))
                zf.writestr("profiles/1.0.2.1.json", json.dumps({"schema": "vise.profile.v1", "build": "1.0.2.1"}))

            target = root / "runner"
            target.mkdir()
            (target / "xinput1_4.dll").write_bytes(b"EXISTING-NON-VISE-PROXY")

            res = run_cli("install", "--target", str(target), "--bundle", str(bundle_zip), "--platform", "windows", "--json")
            self.assertEqual(res.returncode, 0, res.stdout + res.stderr)
            payload = json.loads(res.stdout)
            self.assertTrue((target / "vise_core.dll").is_file())
            self.assertTrue((target / "xinput1_4.dll").is_file())
            self.assertTrue((target / "xinput1_4.dll.pre-vise.bak").is_file())
            self.assertEqual((target / "xinput1_4.dll.pre-vise.bak").read_bytes(), b"EXISTING-NON-VISE-PROXY")
            self.assertTrue(any(a["action"] == "backup" and a["path"] == "xinput1_4.dll" for a in payload["actions"]))

    def test_install_rejects_corrupt_archives_special_files_and_case_collisions(self) -> None:
        with tempfile.TemporaryDirectory() as tmp:
            root = Path(tmp)
            target = root / "runner"

            # 1. Corrupt ZIP returns clean JSON CliError (exit 2, no traceback).
            bad_zip = root / "corrupt.zip"
            bad_zip.write_bytes(b"not-a-valid-zip-file")
            res_zip = run_cli("install", "--target", str(target), "--bundle", str(bad_zip), "--json")
            self.assertEqual(res_zip.returncode, 2, res_zip.stdout + res_zip.stderr)
            self.assertIn("Failed to read ZIP bundle", json.loads(res_zip.stdout)["error"])

            # 2. Corrupt tar.gz returns clean JSON CliError (exit 2, no traceback).
            bad_tar = root / "corrupt.tar.gz"
            bad_tar.write_bytes(b"not-a-valid-tar-gz")
            res_tar = run_cli("install", "--target", str(target), "--bundle", str(bad_tar), "--json")
            self.assertEqual(res_tar.returncode, 2, res_tar.stdout + res_tar.stderr)
            self.assertIn("Failed to read tar bundle", json.loads(res_tar.stdout)["error"])

            # 3. Case-colliding ZIP entries rejected.
            dup_zip = root / "dup.zip"
            with zipfile.ZipFile(dup_zip, "w") as zf:
                zf.writestr("vise_core.dll", build_minimal_pe64(["vise_core_bootstrap"]))
                zf.writestr("VISE_CORE.DLL", build_minimal_pe64(["vise_core_bootstrap"]))
            res_dup = run_cli("install", "--target", str(target), "--bundle", str(dup_zip), "--json")
            self.assertEqual(res_dup.returncode, 2, res_dup.stdout + res_dup.stderr)
            self.assertIn("case-colliding", json.loads(res_dup.stdout)["error"].lower())

            # 4. Special FIFO entry in tar rejected.
            fifo_tar = root / "fifo.tar.gz"
            with tarfile.open(fifo_tar, "w:gz") as tf:
                ti = tarfile.TarInfo("plugins/evil_pipe")
                ti.type = tarfile.FIFOTYPE
                tf.addfile(ti)
            res_fifo = run_cli("install", "--target", str(target), "--bundle", str(fifo_tar), "--json")
            self.assertEqual(res_fifo.returncode, 2, res_fifo.stdout + res_fifo.stderr)
            self.assertIn("special file", json.loads(res_fifo.stdout)["error"].lower())

    def test_plugins_and_scripts_reject_non_managed_extensions_and_symlinks(self) -> None:
        with tempfile.TemporaryDirectory() as tmp:
            root = Path(tmp)
            target = root / "runner"
            plugins_dir = target / "plugins"
            scripts_dir = target / "scripts"
            plugins_dir.mkdir(parents=True)
            scripts_dir.mkdir(parents=True)

            # Non-plugin and non-script files sitting inside plugins/ and scripts/.
            mnk_ini = plugins_dir / "vise-mnk.ini"
            mnk_ini.write_text("[vise-mnk]\nenabled = 1\n", encoding="utf-8")
            readme = scripts_dir / "README.md"
            readme.write_text("# Notes\n", encoding="utf-8")

            res_p = run_cli("plugins", "disable", "vise-mnk.ini", "--target", str(target), "--json")
            self.assertEqual(res_p.returncode, 2, res_p.stdout + res_p.stderr)
            self.assertIn("non-plugin", json.loads(res_p.stdout)["error"].lower())
            self.assertTrue(mnk_ini.is_file())

            res_s = run_cli("scripts", "disable", "README.md", "--target", str(target), "--json")
            self.assertEqual(res_s.returncode, 2, res_s.stdout + res_s.stderr)
            self.assertIn("non-script", json.loads(res_s.stdout)["error"].lower())
            self.assertTrue(readme.is_file())

            # Symlinked plugin and dangling destination symlink (skip symlink portion on unprivileged NTFS).
            ext_asi = root / "ext.asi"
            ext_asi.write_bytes(build_minimal_pe64(["vise_plugin_init"]))
            symlinks_supported = hasattr(os, "symlink")
            if symlinks_supported:
                try:
                    os.symlink(str(ext_asi), plugins_dir / "linked.asi")
                except (OSError, NotImplementedError):
                    symlinks_supported = False
            if symlinks_supported:
                res_sym = run_cli("plugins", "disable", "linked.asi", "--target", str(target), "--json")
                self.assertEqual(res_sym.returncode, 2, res_sym.stdout + res_sym.stderr)
                self.assertIn("symlink", json.loads(res_sym.stdout)["error"].lower())
                self.assertTrue(ext_asi.is_file())

                real_asi = plugins_dir / "hello.asi"
                real_asi.write_bytes(build_minimal_pe64(["vise_plugin_init"]))
                disabled_dir = plugins_dir / ".disabled"
                disabled_dir.mkdir()
                os.symlink(str(root / "nonexistent_target.asi"), disabled_dir / "hello.asi")
                res_dst = run_cli("plugins", "disable", "hello.asi", "--target", str(target), "--json")
                self.assertEqual(res_dst.returncode, 2, res_dst.stdout + res_dst.stderr)
                self.assertIn("symlink", json.loads(res_dst.stdout)["error"].lower())
                self.assertTrue(real_asi.is_file())

    def test_toggle_and_mnk_refuse_symlinks(self) -> None:
        if not hasattr(os, "symlink"):
            self.skipTest("os.symlink not supported on this platform")
        with tempfile.TemporaryDirectory() as tmp:
            root = Path(tmp)
            target = root / "runner"
            plugins_dir = target / "plugins"
            plugins_dir.mkdir(parents=True)
            (target / "vise_core.dll").write_bytes(build_minimal_pe64(["vise_core_bootstrap"]))
            (target / "xinput1_4.dll").write_bytes(build_minimal_pe64(["XInputGetState"]))

            # Dangling symlink at xinput1_4.dll.off must prevent toggle --off.
            try:
                os.symlink(str(root / "outside_proxy.off"), target / "xinput1_4.dll.off")
            except (OSError, NotImplementedError):
                self.skipTest("symlinks unavailable without elevated privileges on this platform")
            res_tog = run_cli("toggle", str(target), "--off", "--json")
            self.assertEqual(res_tog.returncode, 2, res_tog.stdout + res_tog.stderr)
            self.assertIn("symlink", json.loads(res_tog.stdout)["error"].lower())
            self.assertTrue((target / "xinput1_4.dll").is_file())

            # Symlinked plugins/vise-mnk.ini must prevent mnk --enable from overwriting outside file.
            outside_mnk = root / "outside_mnk.ini"
            outside_mnk.write_text("KEEP-MNK", encoding="utf-8")
            os.symlink(str(outside_mnk), plugins_dir / "vise-mnk.ini")
            res_mnk = run_cli("mnk", str(target), "--enable", "--json")
            self.assertEqual(res_mnk.returncode, 2, res_mnk.stdout + res_mnk.stderr)
            self.assertIn("symlink", json.loads(res_mnk.stdout)["error"].lower())
            self.assertEqual(outside_mnk.read_text(encoding="utf-8"), "KEEP-MNK")

    def test_apply_install_ini_defaults_deduplicates_settings_and_bounds(self) -> None:
        import importlib.util

        spec = importlib.util.spec_from_file_location("vise_manage_mod", str(CLI_PATH))
        self.assertIsNotNone(spec)
        assert spec is not None and spec.loader is not None
        mod = importlib.util.module_from_spec(spec)
        sys.modules["vise_manage_mod"] = mod
        spec.loader.exec_module(mod)

        # Both defaults appear once, even when the input repeats old settings.
        for raw_ini in (
            b"[vise]\nenable_overlay = true\nenable_overlay = false\n",
            b"[vise]\nenable_overlay = false\nenable_overlay = true\nmax_scripts = 16\n[luau]\nmax_scripts = 8\n",
        ):
            safe = mod.apply_install_ini_defaults(raw_ini).decode("utf-8")
            parsed = mod.parse_vise_ini_text(safe)
            self.assertTrue(parsed.ok, parsed.errors)
            self.assertIs(parsed.config["enable_overlay"], True)
            self.assertEqual(parsed.config["max_scripts"], 32)
            self.assertEqual(parsed.duplicate_keys, [])
            self.assertEqual(safe.lower().count("enable_overlay"), 1)

        # Bounded stream reader enforces both per-entry and remaining-total limits.
        with self.assertRaises(mod.CliError):
            mod._read_bounded_stream(io.BytesIO(b"A" * 20), 10, 100, "big.bin")
        with self.assertRaises(mod.CliError):
            mod._read_bounded_stream(io.BytesIO(b"A" * 20), 100, 10, "total.bin")
        self.assertEqual(mod._read_bounded_stream(io.BytesIO(b"OK"), 10, 10, "ok.bin"), b"OK")

        # inspect_binary_file enforces MAX_BINARY_INSPECT_BYTES without reading oversized files.
        with tempfile.TemporaryDirectory() as tmp:
            big = Path(tmp) / "oversized.dll"
            big.write_bytes(b"MZ" + b"\x00" * 128)
            orig_cap = mod.MAX_BINARY_INSPECT_BYTES
            try:
                mod.MAX_BINARY_INSPECT_BYTES = 64
                info = mod.inspect_binary_file(big)
                self.assertFalse(info.valid)
                self.assertIn("maximum inspection size", info.error or "")
            finally:
                mod.MAX_BINARY_INSPECT_BYTES = orig_cap

    def test_doctor_accepts_luau_section_and_warns_on_keys_it_ignores(self) -> None:
        with tempfile.TemporaryDirectory() as tmp:
            root = Path(tmp)
            win_zip = root / "win.zip"
            self._create_windows_bundle_zip(win_zip)
            target = root / "runner"
            self.assertEqual(
                run_cli("install", "--target", str(target), "--bundle", str(win_zip)).returncode,
                0,
            )

            # 1. Luau limits under [luau] are valid, as core_config.cpp and luau_config.cpp read them.
            (target / "vise.ini").write_text(
                "[vise]\n"
                "tick_hz = 60\n"
                "enable_overlay = false\n"
                "[luau]\n"
                "max_scripts = 16\n"
                "max_source_bytes = 131072\n"
                "max_storage_bytes = 131072\n",
                encoding="utf-8",
            )
            res_ok = run_cli("doctor", "--target", str(target), "--json")
            self.assertEqual(res_ok.returncode, 0, res_ok.stdout + res_ok.stderr)
            rep_ok = json.loads(res_ok.stdout)
            self.assertTrue(rep_ok["config"]["ok"])
            self.assertEqual(rep_ok["config"]["values"]["max_scripts"], 16)
            self.assertEqual(rep_ok["config"]["values"]["max_storage_bytes"], 131072)
            self.assertEqual(rep_ok["config"]["ignored_luau_keys"], [])
            limits_chk = next(c for c in rep_ok["checks"] if c["id"] == "config.luau_limits")
            self.assertEqual(limits_chk["severity"], "ok")

            # 2. Other keys under [luau] are skipped by the core: warn, keep defaults, never fail.
            (target / "vise.ini").write_text(
                "[luau]\n"
                "tick_hz = 30\n"
                "max_scrpts = 4\n"
                "instruction_limit = 500000\n",
                encoding="utf-8",
            )
            res_ign = run_cli("doctor", "--target", str(target), "--json")
            self.assertEqual(res_ign.returncode, 0, res_ign.stdout + res_ign.stderr)
            rep_ign = json.loads(res_ign.stdout)
            self.assertEqual(rep_ign["status"], "warnings")
            self.assertTrue(rep_ign["config"]["ok"])
            self.assertEqual(rep_ign["config"]["values"]["tick_hz"], 60)
            self.assertEqual(rep_ign["config"]["values"]["max_scripts"], 32)
            fixes = {
                c["id"].rsplit(".", 1)[-1]: c["fix"]
                for c in rep_ign["checks"]
                if c["id"].startswith("config.vise_ini.ignored_luau_key.")
            }
            self.assertEqual(set(fixes), {"tick_hz", "max_scrpts", "instruction_limit"})
            self.assertIn("under [vise]", fixes["tick_hz"])
            self.assertIn("'max_scripts'", fixes["max_scrpts"])
            self.assertIn("Remove 'instruction_limit'", fixes["instruction_limit"])

            # 3. Syntax errors under [luau] still fail, as core_config.cpp rejects them in any section.
            (target / "vise.ini").write_text("[luau]\nmax_scripts\n", encoding="utf-8")
            res_syn = run_cli("doctor", "--target", str(target), "--json")
            self.assertEqual(res_syn.returncode, 1)
            self.assertFalse(json.loads(res_syn.stdout)["config"]["ok"])

    def test_install_force_config_backs_up_a_changed_vise_ini(self) -> None:
        with tempfile.TemporaryDirectory() as tmp:
            root = Path(tmp).resolve()
            win_zip = root / "win.zip"
            self._create_windows_bundle_zip(win_zip)
            target = root / "runner"
            install = ("install", "--target", str(target), "--bundle", str(win_zip))
            self.assertEqual(run_cli(*install).returncode, 0)
            self.assertEqual(list(target.glob("vise.ini.bak-*")), [])

            custom_ini = "[vise]\ntick_hz = 120\nenable_overlay = false\n"
            (target / "vise.ini").write_text(custom_ini, encoding="utf-8")

            # Dry run reports the backup without writing it.
            res_dry = run_cli(*install, "--force-config", "--dry-run", "--json")
            self.assertEqual(res_dry.returncode, 0, res_dry.stderr)
            self.assertIn("backup", [a["action"] for a in json.loads(res_dry.stdout)["actions"]])
            self.assertEqual(list(target.glob("vise.ini.bak-*")), [])

            res = run_cli(*install, "--force-config")
            self.assertEqual(res.returncode, 0, res.stderr)
            backups = list(target.glob("vise.ini.bak-*"))
            self.assertEqual(len(backups), 1)
            self.assertRegex(backups[0].name, r"^vise\.ini\.bak-\d{8}-\d{6}$")
            self.assertEqual(backups[0].read_text(encoding="utf-8"), custom_ini)
            self.assertIn(f"Previous vise.ini saved to {backups[0]}", res.stdout)
            self.assertNotEqual((target / "vise.ini").read_text(encoding="utf-8"), custom_ini)

            # vise.ini now matches the bundle default: nothing to back up.
            res_same = run_cli(*install, "--force-config", "--json")
            self.assertEqual(res_same.returncode, 0, res_same.stderr)
            self.assertIsNone(json.loads(res_same.stdout)["vise_ini_backup"])
            self.assertEqual(len(list(target.glob("vise.ini.bak-*"))), 1)

            # Each later change gets its own backup (a -N suffix within the same second).
            (target / "vise.ini").write_text(custom_ini, encoding="utf-8")
            self.assertEqual(run_cli(*install, "--force-config").returncode, 0)
            (target / "vise.ini").write_text(custom_ini, encoding="utf-8")
            self.assertEqual(run_cli(*install, "--force-config").returncode, 0)
            self.assertEqual(len(list(target.glob("vise.ini.bak-*"))), 3)

    def test_install_force_config_refuses_symlinked_vise_ini_before_any_backup(self) -> None:
        if not hasattr(os, "symlink"):
            self.skipTest("os.symlink not supported on this platform")
        with tempfile.TemporaryDirectory() as tmp:
            root = Path(tmp)
            win_zip = root / "win.zip"
            self._create_windows_bundle_zip(win_zip)
            target = root / "runner"
            target.mkdir()
            outside_ini = root / "outside_ini.txt"
            outside_ini.write_text("[vise]\ntick_hz = 120\n", encoding="utf-8")
            try:
                os.symlink(str(outside_ini), target / "vise.ini")
            except (OSError, NotImplementedError):
                self.skipTest("symlinks unavailable without elevated privileges on this platform")

            before = sorted(p.name for p in root.iterdir())
            install = ("install", "--target", str(target), "--bundle", str(win_zip), "--force-config")
            for extra in (("--dry-run", "--json"), ("--json",)):
                res = run_cli(*install, *extra)
                self.assertEqual(res.returncode, 2, res.stdout + res.stderr)
                self.assertIn("symlink", json.loads(res.stdout)["error"].lower())
                self.assertEqual(list(target.glob("vise.ini.bak-*")), [])
                self.assertEqual(sorted(p.name for p in root.iterdir()), before)
                self.assertEqual(outside_ini.read_text(encoding="utf-8"), "[vise]\ntick_hz = 120\n")

    def test_vise_ini_backup_never_replaces_a_backup_made_first(self) -> None:
        import importlib.util

        spec = importlib.util.spec_from_file_location("vise_manage_mod", str(CLI_PATH))
        assert spec is not None and spec.loader is not None
        mod = importlib.util.module_from_spec(spec)
        sys.modules["vise_manage_mod"] = mod
        spec.loader.exec_module(mod)

        with tempfile.TemporaryDirectory() as tmp:
            target = Path(tmp)
            stamp = mod.time.strftime("%Y%m%d-%H%M%S")
            orig_strftime = mod.time.strftime
            mod.time.strftime = lambda _fmt: stamp
            try:
                base = target / f"vise.ini.bak-{stamp}"
                base.write_bytes(b"FIRST")

                # Without data: only the next free name, nothing written.
                self.assertEqual(mod._vise_ini_backup(target), target / f"{base.name}-2")
                self.assertFalse((target / f"{base.name}-2").exists())

                # Another install creates -2 between the free-name check and the write: the
                # exclusive create fails and the backup moves on to -3.
                real_open = open

                def racing_open(path, mode="r", *args, **kwargs):
                    if mode == "xb" and Path(path).name == f"{base.name}-2":
                        Path(path).write_bytes(b"RACED")
                    return real_open(path, mode, *args, **kwargs)

                mod.open = racing_open
                try:
                    made = mod._vise_ini_backup(target, b"MINE")
                finally:
                    del mod.open
                self.assertEqual(made, target / f"{base.name}-3")
                self.assertEqual(made.read_bytes(), b"MINE")
                self.assertEqual(base.read_bytes(), b"FIRST")
                self.assertEqual((target / f"{base.name}-2").read_bytes(), b"RACED")
            finally:
                mod.time.strftime = orig_strftime

    def test_lookup_suggests_close_native_names_when_nothing_matches(self) -> None:
        res = run_cli("lookup", "PLAYER_PED_IDD", "--json")
        self.assertEqual(res.returncode, 0, res.stderr)
        data = json.loads(res.stdout)
        self.assertEqual(data["total_matches"], 0)
        self.assertEqual(data["suggestions"][0], "PLAYER::PLAYER_PED_ID")

        res_ns = run_cli("lookup", "PLAYER::PLAYER_PED_IDD", "--json")
        self.assertEqual(json.loads(res_ns.stdout)["suggestions"][0], "PLAYER::PLAYER_PED_ID")

        res_tbl = run_cli("lookup", "PLAYER_PED_IDD")
        self.assertEqual(res_tbl.returncode, 0, res_tbl.stderr)
        self.assertIn("No matches found. Did you mean: PLAYER::PLAYER_PED_ID", res_tbl.stdout)

        # Matches and unrelated queries carry no suggestions.
        self.assertEqual(json.loads(run_cli("lookup", "PLAYER_PED_ID", "--json").stdout)["suggestions"], [])
        res_none = run_cli("lookup", "zzzzqqqq", "--json")
        self.assertEqual(json.loads(res_none.stdout)["suggestions"], [])
        self.assertNotIn("Did you mean", run_cli("lookup", "zzzzqqqq").stdout)

    def _install_version(self, root: Path, target: Path, version: str, *flags: str) -> dict:
        """Install a Windows bundle whose plugin and scripts differ per version."""
        bundle = root / f"bundle-{version}.zip"
        with zipfile.ZipFile(bundle, "w") as zf:
            zf.writestr("vise_core.dll", build_minimal_pe64(["vise_core_bootstrap"]))
            zf.writestr("xinput1_4.dll", build_minimal_pe64(["XInputGetState"]))
            zf.writestr(
                "plugins/vise-menu.asi",
                build_minimal_pe64(["vise_plugin_init", "vise_plugin_shutdown", f"v{version}"]),
            )
            zf.writestr("scripts/trainer.luau", f"-- trainer {version}\n")
            zf.writestr("scripts/lib/util.luau", f"-- util {version}\n")
        res = run_cli(
            "install", "--target", str(target), "--bundle", str(bundle),
            "--platform", "windows", "--json", *flags,
        )
        self.assertEqual(res.returncode, 0, res.stdout + res.stderr)
        return json.loads(res.stdout)

    def test_install_keeps_user_edited_scripts_across_upgrades(self) -> None:
        with tempfile.TemporaryDirectory() as tmp:
            root = Path(tmp)
            target = root / "runner"
            self._install_version(root, target, "1")
            edited = target / "scripts" / "lib" / "util.luau"
            edited.write_bytes(b"-- my edit\n")

            for version in ("2", "3"):  # the edit must survive more than one upgrade
                result = self._install_version(root, target, version)
                self.assertEqual(edited.read_bytes(), b"-- my edit\n")
                self.assertIn(
                    ("keep", "scripts/lib/util.luau"),
                    [(a["action"], a["path"]) for a in result["actions"]],
                )
                # An untouched script still upgrades.
                self.assertEqual(
                    (target / "scripts" / "trainer.luau").read_bytes(),
                    f"-- trainer {version}\n".encode(),
                )

    def test_install_leaves_disabled_plugins_and_scripts_disabled(self) -> None:
        with tempfile.TemporaryDirectory() as tmp:
            root = Path(tmp)
            target = root / "runner"
            self._install_version(root, target, "1")
            for kind, name in (("plugins", "vise-menu.asi"), ("scripts", "trainer.luau")):
                res = run_cli(kind, "disable", name, "--target", str(target))
                self.assertEqual(res.returncode, 0, res.stdout + res.stderr)

            for version in ("2", "3"):
                self._install_version(root, target, version)
                self.assertFalse((target / "plugins" / "vise-menu.asi").exists())
                self.assertFalse((target / "scripts" / "trainer.luau").exists())
                # The disabled copies are upgraded, so enabling them later gets the new build.
                self.assertIn(
                    f"v{version}".encode(),
                    (target / "plugins" / ".disabled" / "vise-menu.asi").read_bytes(),
                )
                self.assertEqual(
                    (target / "scripts" / ".disabled" / "trainer.luau").read_bytes(),
                    f"-- trainer {version}\n".encode(),
                )

    def test_install_preserves_local_plugin_and_core_builds(self) -> None:
        with tempfile.TemporaryDirectory() as tmp:
            root = Path(tmp)
            target = root / "runner"
            plugins = target / "plugins"
            plugins.mkdir(parents=True)
            plugin = plugins / "vise-menu.asi"
            plugin.write_bytes(b"manual plugin")
            self._install_version(root, target, "1", "--dry-run")
            self.assertEqual(list(plugins.iterdir()), [plugin])
            self._install_version(root, target, "1")
            backup = plugins / "vise-menu.asi.pre-vise.bak"
            self.assertEqual(backup.read_bytes(), b"manual plugin")
            self._install_version(root, target, "2")
            self.assertFalse((plugins / "vise-menu.asi.pre-vise.bak-2").exists())
            plugin.write_bytes(b"local rebuild")
            (target / "vise_core.dll").write_bytes(b"rebuilt core")
            self._install_version(root, target, "3")
            self.assertEqual(backup.read_bytes(), b"manual plugin")
            self.assertEqual((plugins / "vise-menu.asi.pre-vise.bak-2").read_bytes(), b"local rebuild")
            self.assertEqual((target / "vise_core.dll.pre-vise.bak").read_bytes(), b"rebuilt core")
            self.assertIn(b"v3", plugin.read_bytes())

    def test_install_backs_up_disabled_linux_plugin(self) -> None:
        with tempfile.TemporaryDirectory() as tmp:
            root = Path(tmp)
            archive = root / "bundle.tar.gz"
            self._create_linux_bundle_tar(archive)
            target = root / "runner"
            disabled = target / "plugins/.disabled"
            disabled.mkdir(parents=True)
            plugin = disabled / "libvise-luau.so"
            plugin.write_bytes(b"custom build")
            result = run_cli("install", "--bundle", str(archive), "--target", str(target),
                             "--platform", "linux", "--json")
            self.assertEqual(result.returncode, 0, result.stdout + result.stderr)
            self.assertFalse((target / "plugins/libvise-luau.so").exists())
            self.assertEqual((disabled / "libvise-luau.so.pre-vise.bak").read_bytes(), b"custom build")
            self.assertTrue(plugin.read_bytes().startswith(b"\x7fELF"))

    def test_install_backs_up_a_differing_script_it_has_no_record_of(self) -> None:
        with tempfile.TemporaryDirectory() as tmp:
            root = Path(tmp)
            target = root / "runner"
            (target / "scripts").mkdir(parents=True)
            script = target / "scripts" / "trainer.luau"
            script.write_bytes(b"-- unknown origin\n")

            self._install_version(root, target, "1", "--dry-run")
            self.assertEqual(sorted(p.name for p in script.parent.iterdir()), ["trainer.luau"])

            self._install_version(root, target, "1")
            self.assertEqual(script.read_bytes(), b"-- trainer 1\n")
            self.assertEqual(
                (script.parent / "trainer.luau.pre-vise.bak").read_bytes(), b"-- unknown origin\n"
            )

    def test_install_never_overwrites_a_foreign_xinput_without_a_new_backup(self) -> None:
        with tempfile.TemporaryDirectory() as tmp:
            root = Path(tmp)
            target = root / "runner"
            target.mkdir()
            proxy = target / "xinput1_4.dll"
            proxy.write_bytes(b"FIRST-FOREIGN")
            self._install_version(root, target, "1")

            proxy.write_bytes(b"SECOND-FOREIGN")  # another tool replaced VISE's proxy
            self._install_version(root, target, "2")

            self.assertEqual((target / "xinput1_4.dll.pre-vise.bak").read_bytes(), b"FIRST-FOREIGN")
            self.assertEqual((target / "xinput1_4.dll.pre-vise.bak-2").read_bytes(), b"SECOND-FOREIGN")

    def test_install_keeps_vise_toggled_off(self) -> None:
        with tempfile.TemporaryDirectory() as tmp:
            root = Path(tmp)
            target = root / "runner"
            self._install_version(root, target, "1")
            res = run_cli("toggle", "--off", "--target", str(target))
            self.assertEqual(res.returncode, 0, res.stdout + res.stderr)
            (target / "xinput1_4.dll.off").write_bytes(b"old proxy")

            self._install_version(root, target, "2")

            self.assertFalse((target / "xinput1_4.dll").exists())
            self.assertEqual(
                (target / "xinput1_4.dll.off").read_bytes(), build_minimal_pe64(["XInputGetState"])
            )
            res = run_cli("toggle", "--on", "--target", str(target))
            self.assertEqual(res.returncode, 0, res.stdout + res.stderr)
            self.assertTrue((target / "xinput1_4.dll").is_file())

    @unittest.skipUnless(os.name == "nt", "only Windows locks a file another process holds open")
    def test_install_changes_nothing_when_a_target_is_locked(self) -> None:
        import ctypes

        with tempfile.TemporaryDirectory() as tmp:
            root = Path(tmp)
            target = root / "runner"
            self._install_version(root, target, "1")
            before = {p: p.read_bytes() for p in target.rglob("*") if p.is_file()}

            create_file = ctypes.windll.kernel32.CreateFileW
            create_file.restype = ctypes.c_void_p
            # GENERIC_READ, FILE_SHARE_READ only, OPEN_EXISTING: what a loaded DLL looks like to us.
            # The plugin changes between versions; unchanged files are skipped and never opened for writing.
            handle = create_file(str(target / "plugins" / "vise-menu.asi"), 0x80000000, 1, None, 3, 0x80, None)
            self.assertNotEqual(handle, ctypes.c_void_p(-1).value)
            try:
                with self.assertRaises(AssertionError) as caught:
                    self._install_version(root, target, "2")
            finally:
                ctypes.windll.kernel32.CloseHandle(ctypes.c_void_p(handle))
            self.assertIn("Close the game", str(caught.exception))
            self.assertNotIn("Traceback", str(caught.exception))
            self.assertEqual({p: p.read_bytes() for p in target.rglob("*") if p.is_file()}, before)

    def test_install_without_a_bundle_lists_the_folders_searched(self) -> None:
        mod = self._load_manager()
        with tempfile.TemporaryDirectory() as tmp:
            repo = Path(tmp)
            (repo / "profiles").mkdir()
            (repo / "profiles" / "1.0.2.1.json").write_text("{}")
            with patch.object(mod, "__file__", str(repo / "scripts" / "vise-manage.py")):
                with self.assertRaises(mod.CliError) as caught:
                    mod.discover_default_bundle("windows")
            self.assertIn(str((repo / "build").resolve()), str(caught.exception))
            self.assertIn("--bundle", str(caught.exception))

    def test_uninstall_removes_only_what_install_wrote(self) -> None:
        with tempfile.TemporaryDirectory() as tmp:
            root = Path(tmp)
            target = root / "runner"
            target.mkdir()
            (target / "xinput1_4.dll").write_bytes(b"FOREIGN")
            (target / "game.exe").write_bytes(b"GAME")
            self._install_version(root, target, "1")
            edited = target / "scripts" / "lib" / "util.luau"
            edited.write_bytes(b"-- my edit\n")
            res = run_cli("plugins", "disable", "vise-menu.asi", "--target", str(target))
            self.assertEqual(res.returncode, 0, res.stdout + res.stderr)

            def snapshot() -> dict:
                return {
                    p.relative_to(target).as_posix(): p.read_bytes()
                    for p in target.rglob("*")
                    if p.is_file()
                }

            before = snapshot()
            res = run_cli("uninstall", "--target", str(target), "--dry-run")
            self.assertEqual(res.returncode, 0, res.stdout + res.stderr)
            self.assertEqual(snapshot(), before)

            res = run_cli("uninstall", "--target", str(target))
            self.assertEqual(res.returncode, 0, res.stdout + res.stderr)
            self.assertEqual(
                snapshot(),
                {"xinput1_4.dll": b"FOREIGN", "game.exe": b"GAME", "scripts/lib/util.luau": b"-- my edit\n"},
            )

    def test_uninstall_ignores_record_entries_vise_could_not_have_written(self) -> None:
        with tempfile.TemporaryDirectory() as tmp:
            root = Path(tmp)
            target = root / "runner"
            target.mkdir()
            outside = root / "outside.txt"
            outside.write_bytes(b"x")
            (target / "save.dat").write_bytes(b"x")
            digest = hashlib.sha256(b"x").hexdigest()
            (target / ".vise-manage-manifest.json").write_text(
                json.dumps({
                    "schema": "vise.manage-manifest.v1", "platform": "windows",
                    "files": [{"path": "../outside.txt", "sha256": digest}, {"path": "save.dat", "sha256": digest},
                              {"path": "vise_core.dll", "sha256": digest}],
                }),
                encoding="utf-8",
            )
            res = run_cli("uninstall", "--target", str(target))
            self.assertEqual(res.returncode, 0, res.stdout + res.stderr)
            self.assertTrue(outside.is_file())
            self.assertTrue((target / "save.dat").is_file())

    def test_uninstall_without_an_install_record_removes_nothing(self) -> None:
        with tempfile.TemporaryDirectory() as tmp:
            target = Path(tmp)
            (target / "vise_core.dll").write_bytes(b"x")
            res = run_cli("uninstall", "--target", str(target))
            self.assertNotEqual(res.returncode, 0)
            self.assertIn("no install record", res.stdout + res.stderr)
            self.assertTrue((target / "vise_core.dll").is_file())

    def _load_manager(self):
        spec = importlib.util.spec_from_file_location("vise_manage_test", str(CLI_PATH))
        assert spec is not None and spec.loader is not None
        mod = importlib.util.module_from_spec(spec)
        with patch.dict(sys.modules, {spec.name: mod}):
            spec.loader.exec_module(mod)
        return mod

    @unittest.skipUnless(os.name == "nt" and POWERSHELL, "Windows runner packager needs PowerShell")
    def test_packaged_windows_examples_keep_their_assets(self) -> None:
        with tempfile.TemporaryDirectory() as tmp:
            root = Path(tmp).resolve()
            for name in (
                "core/Release/vise_core.dll", "adapters/xinput1_4/Release/xinput1_4.dll",
                "compat/Release/ViceHook.dll",
                "plugins/hello-asi/Release/hello.asi", "plugins/luau/Release/vise-luau.asi",
                "plugins/vise-menu/Release/vise-menu.asi", "plugins/vise-mnk/Release/vise-mnk.asi",
                "plugins/vise-vfs/Release/vise-vfs.asi",
            ):
                binary = root / name
                binary.parent.mkdir(parents=True, exist_ok=True)
                exports = (
                    ["scriptRegister", "nativeCall", "vise_compat_vicehook_init"]
                    if name.endswith("ViceHook.dll")
                    else ["vise_plugin_init"]
                )
                binary.write_bytes(build_minimal_pe64(exports))

            package = subprocess.run(
                [POWERSHELL, "-NoProfile", "-ExecutionPolicy", "Bypass", "-File", str(SCRIPT_DIR / "package-runner-bundle.ps1"),
                 "-BuildDir", str(root), "-OutDir", str(root / "dist"), "-Config", "Release"],
                capture_output=True, text=True, errors="replace", timeout=120,
            )
            self.assertEqual(package.returncode, 0, package.stdout + package.stderr)
            archive, = (root / "dist").glob("*.zip")
            target = root / "runner"
            install = run_cli("install", "--bundle", str(archive), "--target", str(target), "--json")
            self.assertEqual(install.returncode, 0, install.stdout + install.stderr)
            with zipfile.ZipFile(archive) as bundle:
                extracted = root / "extracted"
                bundle.extractall(extracted)
                payloads = [e for e in bundle.infolist() if not e.is_dir()]
                self.assertEqual(json.loads(install.stdout)["verified_checksums"], len(payloads) - 1)
            cli, = extracted.rglob("vise-manage.py")
            release = cli.parent.parent
            self.assertTrue((release / "ViceHook.dll").is_file())
            self.assertTrue((target / "ViceHook.dll").is_file())
            self.assertTrue((release / "docs/compat-layer.md").is_file())
            self.assertTrue((release / "docs/modder-dx.md").is_file())
            self.assertTrue((target / "scripts/lib/entity_meta.luau").is_file())
            self.assertTrue((target / "scripts/lib/prompt_hub.luau").is_file())
            self.assertTrue((target / "scripts/examples/perf_hud.luau").is_file())
            bundle_meta = json.loads((release / "vise-bundle.json").read_text(encoding="utf-8"))
            self.assertIn("ViceHook.dll", bundle_meta.get("compat_libraries", []))
            self.assertIn("plugins/locales/", bundle_meta.get("preserved_user_files", []))
            locale_readme = "plugins/locales/README.txt"
            self.assertIn(b"<lang>.json", (release / locale_readme).read_bytes())
            self.assertEqual((target / locale_readme).read_bytes(), (release / locale_readme).read_bytes())
            self.assertTrue((release / "tools/ragetools-pr-patches.json").is_file())
            for args in (
                ["validate", "scripts/lib/math_helpers.luau", "--strict", "--check"],
                ["install", "--target", str(root / "second"), "--dry-run", "--json"],
            ):
                proc = subprocess.run([sys.executable, str(cli), *args], cwd=release,
                                      capture_output=True, text=True, timeout=60)
                self.assertEqual(proc.returncode, 0, proc.stdout + proc.stderr)
            self.assertEqual(json.loads(proc.stdout)["verified_checksums"], len(payloads) - 1)
            lookup = subprocess.run(
                [sys.executable, str(cli), "lookup", "PLAYER_PED_ID", "--kind", "native", "--json"],
                cwd=release, capture_output=True, text=True, timeout=60,
            )
            self.assertEqual(lookup.returncode, 0, lookup.stdout + lookup.stderr)
            self.assertIn("tools/ragetools-pr-patches.json", lookup.stdout)
            (release / "tools/validate-luau-scripts.py").write_bytes(b"changed")
            damaged = subprocess.run(
                [sys.executable, str(cli), "install", "--target", str(root / "second"), "--json"],
                cwd=root, capture_output=True, text=True, timeout=60,
            )
            self.assertEqual(damaged.returncode, 2)
            self.assertIn("SHA-256 mismatch", damaged.stdout)
            self.assertFalse((root / "second").exists())
            for asset in ("lib/ui_kit_atlas.png", "examples/ui_kit_examples/banner.png",
                          "examples/game_ui_quadrants.png", "examples/game_ui_demo/icon.png",
                          "examples/game_ui_demo/wallpaper.png", "examples/game_ui_demo/wallpaper_blurred.png",
                          "examples/game_ui_demo/click.wav"):
                with self.subTest(asset=asset):
                    self.assertEqual((target / "scripts" / asset).read_bytes(), (SCRIPT_DIR / asset).read_bytes())

    def test_install_checks_raw_bundle_before_planning_or_writing(self) -> None:
        with tempfile.TemporaryDirectory() as tmp:
            root = Path(tmp)
            target = root / "runner"
            bundle = root / "bundle.zip"
            files = {"vise_core.dll": build_minimal_pe64(["vise_core_bootstrap"]),
                     "vise.ini": b"enable_overlay = true\n", "scripts/my mod.luau": b"-- test"}
            lines = [f"{hashlib.sha256(data).hexdigest().upper()}  {name}\r\n"
                     for name, data in files.items()]
            good = "".join(lines)
            for checksums in ("", good + lines[0], good + "../oops", good.replace("vise.ini", "gone"),
                              good.replace("vise.ini", "../vise.ini"), good[:-len(lines[-1])],
                              "0" * 64 + good[64:], good):
                with self.subTest(checksums=checksums):
                    with zipfile.ZipFile(bundle, "w") as archive:
                        for name, data in files.items():
                            archive.writestr("release/" + name, data)
                        archive.writestr("release/SHA256SUMS.txt", checksums)
                    for flags in (["--dry-run"], []):
                        result = run_cli("install", "--bundle", str(bundle), "--target", str(target),
                                         "--json", *flags)
                        report = json.loads(result.stdout)
                        if checksums == good:
                            self.assertEqual(result.returncode, 0, report)
                            self.assertEqual(report["verified_checksums"], 3)
                        else:
                            self.assertEqual(result.returncode, 2, report)
                            self.assertIn("SHA256SUMS.txt", report["error"])
                        if flags or checksums != good:
                            self.assertFalse(target.exists())
            self.assertIn("enable_overlay = true", (target / "vise.ini").read_text())

    def test_install_rejects_directory_conflicts_during_dry_run(self) -> None:
        with tempfile.TemporaryDirectory() as tmp:
            root = Path(tmp)
            target = root / "runner"
            target.mkdir()
            (target / "profiles").write_bytes(b"personal")
            bundle = root / "win.zip"
            self._create_windows_bundle_zip(bundle)
            for flags in (["--dry-run"], []):
                result = run_cli("install", "--bundle", str(bundle), "--target", str(target),
                                 "--json", *flags)
                self.assertEqual(result.returncode, 2, result.stdout)
                self.assertIn("profiles", json.loads(result.stdout)["error"])
                self.assertEqual(list(target.iterdir()), [target / "profiles"])
                self.assertEqual((target / "profiles").read_bytes(), b"personal")

    def test_install_aborts_before_writes_when_binary_backup_is_incomplete(self) -> None:
        mod = self._load_manager()
        with tempfile.TemporaryDirectory() as tmp:
            root = Path(tmp)
            target = root / "runner"
            (target / "plugins").mkdir(parents=True)
            source = target / "plugins/vise-menu.asi"
            source.write_bytes(b"custom build")
            self._install_version(root, target, "1", "--dry-run")
            args = mod.build_parser().parse_args(["install", "--target", str(target),
                                                  "--bundle", str(root / "bundle-1.zip")])
            with patch.object(mod.shutil, "copyfileobj", lambda src, dst: dst.write(src.read(2))):
                with self.assertRaisesRegex(mod.CliError, "changed while backing up"):
                    mod.cmd_install(args)
            self.assertEqual(source.read_bytes(), b"custom build")
            self.assertFalse((target / "vise_core.dll").exists())
            self.assertFalse((target / mod.MANIFEST_FILE_NAME).exists())

    def test_install_rolls_back_updates_and_creations_on_manifest_failure(self) -> None:
        mod = self._load_manager()
        with tempfile.TemporaryDirectory() as tmp:
            root = Path(tmp)
            target = root / "runner"
            self._install_version(root, target, "1")
            self._install_version(root, target, "2", "--dry-run")
            (target / "scripts/trainer.luau").unlink()

            def inventory():
                return {p.relative_to(target): p.read_bytes() for p in target.rglob("*") if p.is_file()}

            before = inventory()
            replace = os.replace
            def locked(src, dst):
                if dst.name == mod.MANIFEST_FILE_NAME:
                    self.assertNotEqual(before, inventory())
                    raise PermissionError("locked manifest")
                replace(src, dst)

            args = mod.build_parser().parse_args(["install", "--target", str(target),
                                                  "--bundle", str(root / "bundle-2.zip")])
            with patch.object(mod.os, "replace", locked):
                with self.assertRaisesRegex(mod.CliError, "locked manifest"):
                    mod.cmd_install(args)
            self.assertEqual(inventory(), before)

    def test_ctrl_c_between_replace_and_journal_restores_originals(self) -> None:
        mod = self._load_manager()
        with tempfile.TemporaryDirectory() as tmp:
            root = Path(tmp)
            old, new = root / "existing", root / "new"
            old.write_bytes(b"old")
            replace = os.replace
            original_handler = signal.getsignal(signal.SIGINT)

            def interrupt_after_replace(src, dst):
                replace(src, dst)
                if dst == new:
                    # Invoke the installed handler directly, without signaling the test runner.
                    signal.getsignal(signal.SIGINT)(signal.SIGINT, None)

            with patch.object(mod.os, "replace", interrupt_after_replace):
                with self.assertRaisesRegex(mod.CliError, "cancelled by user"):
                    mod._apply_install(root, [(old, b"upgrade", False), (new, b"new", False)])
            self.assertIs(signal.getsignal(signal.SIGINT), original_handler)
            self.assertEqual(list(root.iterdir()), [old])
            self.assertEqual(old.read_bytes(), b"old")

    def test_install_incomplete_rollback_retains_original(self) -> None:
        mod = self._load_manager()
        with tempfile.TemporaryDirectory() as tmp:
            root = Path(tmp)
            dest = root / "existing"
            dest.write_bytes(b"original")
            replace = os.replace
            def locked(src, dst):
                if dst != dest or src.name.startswith(".vise-old-"):
                    raise PermissionError("locked")
                replace(src, dst)

            with patch.object(mod.os, "replace", locked):
                with self.assertRaisesRegex(mod.CliError, "Rollback incomplete") as failure:
                    mod._apply_install(root, [(dest, b"upgrade", False), (root / "last", b"", False)])
            recovery, = root.glob(".vise-old-*")
            self.assertIn(str(recovery), str(failure.exception))
            self.assertEqual(recovery.read_bytes(), b"original")

    def test_install_and_doctor_respect_disabled_proxy_and_mods(self) -> None:
        with tempfile.TemporaryDirectory() as tmp:
            root = Path(tmp)
            target = root / "runner"
            self._install_version(root, target, "1")
            proxy = target / "xinput1_4.dll"
            off = proxy.rename(target / "xinput1_4.dll.off")
            os.utime(off, (1000000000, 1000000000))
            for rel in ("plugins/vise-menu.asi", "scripts/trainer.luau"):
                path = target / rel
                disabled = path.parent / ".disabled"
                disabled.mkdir()
                path.rename(disabled / path.name)
            self._install_version(root, target, "2")
            self.assertFalse(proxy.exists())
            self.assertEqual(off.stat().st_mtime, 1000000000)
            report = json.loads(run_cli("doctor", "--target", str(target), "--json").stdout)
            self.assertEqual(report["manifest"]["missing"], [])
            self.assertEqual(report["manifest"]["modified"], [])
            off.write_bytes(b"changed")
            self._install_version(root, target, "3")
            self.assertFalse(proxy.exists())
            self.assertEqual((target / "xinput1_4.dll.off.pre-vise.bak").read_bytes(), b"changed")
            self.assertEqual(off.read_bytes(), build_minimal_pe64(["XInputGetState"]))

    def test_atomic_write_keeps_the_old_file_when_replacing_fails(self) -> None:
        mod = self._load_manager()
        with tempfile.TemporaryDirectory() as tmp:
            dest = Path(tmp) / "vise_core.dll"
            dest.write_bytes(b"OLD")

            def locked(_src, _dst):
                raise PermissionError("file in use")

            orig_replace = mod.os.replace
            mod.os.replace = locked
            try:
                with self.assertRaises(PermissionError):
                    mod._atomic_write(dest, b"NEW")
            finally:
                mod.os.replace = orig_replace
            self.assertEqual(dest.read_bytes(), b"OLD")
            self.assertEqual([p.name for p in Path(tmp).iterdir()], ["vise_core.dll"])

    def test_vicehook_install_upgrade_backup_rollback_uninstall_and_locales_preserved(self) -> None:
        mod = self._load_manager()
        with tempfile.TemporaryDirectory() as tmp:
            root = Path(tmp).resolve()
            target = root / "runner"
            (target / "plugins" / "locales").mkdir(parents=True)

            foreign_vh = build_minimal_pe64(["scriptRegister", "nativeCall"])
            (target / "ViceHook.dll").write_bytes(foreign_vh)
            plugin_bridge = target / "plugins" / "ViceHook.dll"
            plugin_backup = plugin_bridge.with_name("ViceHook.dll.pre-vise.bak")
            plugin_bridge.write_bytes(foreign_vh)
            user_locale = target / "plugins" / "locales" / "es.json"
            user_locale.write_text('{"_name": "Espanol", "Player": "Jugador"}\n', encoding="utf-8")

            def make_vh_bundle(version: str) -> Path:
                bundle_zip = root / f"vh-bundle-{version}.zip"
                vh_bytes = build_minimal_pe64(
                    ["scriptRegister", "nativeCall", "vise_compat_vicehook_init", f"vh_v{version}"]
                )
                core_bytes = build_minimal_pe64(["vise_core_bootstrap", f"core_v{version}"])
                proxy_bytes = build_minimal_pe64(["XInputGetState", f"proxy_v{version}"])
                files = {
                    "xinput1_4.dll": proxy_bytes,
                    "vise_core.dll": core_bytes,
                    "ViceHook.dll": vh_bytes,
                    "profiles/1.0.2.1.json": sample_profile_bytes(),
                    "profiles/natives.1.0.2.1.json": sample_natives_bytes(),
                }
                sums = "".join(
                    f"{hashlib.sha256(data).hexdigest()}  {rel}\n" for rel, data in sorted(files.items())
                ).encode("utf-8")
                with zipfile.ZipFile(bundle_zip, "w") as zf:
                    for rel, data in files.items():
                        zf.writestr(f"VISE-Runner-Bundle-{version}-windows-x64/{rel}", data)
                    zf.writestr(f"VISE-Runner-Bundle-{version}-windows-x64/SHA256SUMS.txt", sums)
                return bundle_zip

            b1 = make_vh_bundle("1")
            res1 = run_cli("install", "--platform", "windows", "--target", str(target), "--bundle", str(b1), "--json")
            self.assertEqual(res1.returncode, 0, res1.stdout + res1.stderr)
            self.assertEqual((target / "ViceHook.dll.pre-vise.bak").read_bytes(), foreign_vh)
            self.assertFalse(plugin_bridge.exists())
            self.assertEqual(plugin_backup.read_bytes(), foreign_vh)
            vh_v1 = (target / "ViceHook.dll").read_bytes()
            self.assertNotEqual(vh_v1, foreign_vh)
            manifest = json.loads((target / mod.MANIFEST_FILE_NAME).read_text(encoding="utf-8"))
            tracked = {entry["path"]: entry["sha256"] for entry in manifest["files"]}
            self.assertEqual(tracked.get("ViceHook.dll"), hashlib.sha256(vh_v1).hexdigest())
            self.assertTrue(user_locale.is_file())

            # Clean upgrade v1 -> v2 must not create a second backup
            b2 = make_vh_bundle("2")
            res2 = run_cli("install", "--platform", "windows", "--target", str(target), "--bundle", str(b2), "--json")
            self.assertEqual(res2.returncode, 0, res2.stdout + res2.stderr)
            vh_v2 = (target / "ViceHook.dll").read_bytes()
            self.assertNotEqual(vh_v2, vh_v1)
            self.assertFalse((target / "ViceHook.dll.pre-vise.bak-2").exists())
            self.assertEqual(user_locale.read_text(encoding="utf-8"), '{"_name": "Espanol", "Player": "Jugador"}\n')

            plugin_bridge.write_bytes(foreign_vh)

            # Rollback on manifest failure during v3 upgrade restores v2 ViceHook.dll
            b3 = make_vh_bundle("3")
            orig_replace = os.replace

            def fail_manifest(src, dst):
                if Path(dst).name == mod.MANIFEST_FILE_NAME:
                    raise PermissionError("locked manifest")
                orig_replace(src, dst)

            args = mod.build_parser().parse_args(
                ["install", "--platform", "windows", "--target", str(target), "--bundle", str(b3)]
            )
            with patch.object(mod.os, "replace", fail_manifest):
                with self.assertRaisesRegex(mod.CliError, "locked manifest"):
                    mod.cmd_install(args)
            self.assertEqual((target / "ViceHook.dll").read_bytes(), vh_v2)

            self.assertEqual(plugin_bridge.read_bytes(), foreign_vh)
            good = run_cli("install", "--platform", "windows", "--target", str(target), "--bundle", str(b3))
            self.assertEqual(good.returncode, 0, good.stdout + good.stderr)
            self.assertFalse(plugin_bridge.exists())

            # Uninstall removes VISE's ViceHook.dll, restores foreign backup, preserves plugins/locales/
            res_un = run_cli("uninstall", "--target", str(target), "--json")
            self.assertEqual(res_un.returncode, 0, res_un.stdout + res_un.stderr)
            self.assertEqual((target / "ViceHook.dll").read_bytes(), foreign_vh)
            self.assertFalse((target / "ViceHook.dll.pre-vise.bak").exists())
            self.assertEqual(plugin_bridge.read_bytes(), foreign_vh)
            self.assertFalse(plugin_backup.exists())
            self.assertTrue(user_locale.is_file())

    def test_doctor_classifies_vicehook_and_shvi_compat_plugins(self) -> None:
        with tempfile.TemporaryDirectory() as tmp:
            root = Path(tmp).resolve()
            win_runner = root / "win_runner"
            (win_runner / "plugins" / "locales").mkdir(parents=True)
            (win_runner / "profiles").mkdir(parents=True)
            (win_runner / "scripts").mkdir(parents=True)
            (win_runner / "xinput1_4.dll").write_bytes(build_minimal_pe64(["XInputGetState"]))
            (win_runner / "vise_core.dll").write_bytes(build_minimal_pe64(["vise_core_bootstrap"]))
            (win_runner / "ViceHook.dll").write_bytes(
                build_minimal_pe64(["scriptRegister", "nativeCall", "vise_compat_vicehook_init"])
            )
            (win_runner / "profiles" / "1.0.2.1.json").write_bytes(sample_profile_bytes())
            (win_runner / "profiles" / "natives.1.0.2.1.json").write_bytes(sample_natives_bytes())
            (win_runner / "plugins" / "vh_mod.asi").write_bytes(
                build_minimal_pe64([], imports=["KERNEL32.dll", "ViceHook.dll"])
            )
            (win_runner / "plugins" / "shvi_mod.asi").write_bytes(
                build_minimal_pe64(["shvi_plugin_load", "shvi_plugin_unload"])
            )
            (win_runner / "plugins" / "locales" / "fr.json").write_text('{"_name": "Francais"}\n', encoding="utf-8")

            doc_ok = run_cli("doctor", "--platform", "windows", "--target", str(win_runner), "--json")
            self.assertEqual(doc_ok.returncode, 0, doc_ok.stdout + doc_ok.stderr)
            rep_ok = json.loads(doc_ok.stdout)
            self.assertEqual(rep_ok["status"], "healthy", rep_ok["checks"])
            by_name = {p["name"]: p for p in rep_ok["plugins"]}
            self.assertEqual(by_name["vh_mod.asi"]["compat_layer"], "vicehook")
            self.assertTrue(by_name["vh_mod.asi"]["imports_vicehook_dll"])
            self.assertEqual(by_name["shvi_mod.asi"]["compat_layer"], "scripthook-vi")
            self.assertTrue(by_name["shvi_mod.asi"]["exports_shvi_plugin_load"])
            checks_by_id = {c["id"]: c for c in rep_ok["checks"]}
            self.assertEqual(checks_by_id["plugin.vh_mod.asi"]["status"], "ok")
            self.assertEqual(checks_by_id["plugin.shvi_mod.asi"]["status"], "ok")
            self.assertEqual(checks_by_id["compat.vicehook"]["status"], "ok")
            self.assertEqual(checks_by_id["config.vise_menu_locales"]["status"], "ok")

            # plugins list human output labels compat layers cleanly
            plist = run_cli("plugins", "list", "--target", str(win_runner))
            self.assertEqual(plist.returncode, 0, plist.stdout + plist.stderr)
            self.assertIn("VICEHOOK-COMPAT", plist.stdout)
            self.assertIn("SHVI-COMPAT", plist.stdout)

            # Removing ViceHook.dll while a ViceHook-importing .asi is installed emits a clean warning
            (win_runner / "ViceHook.dll").unlink()
            doc_missing = run_cli("doctor", "--platform", "windows", "--target", str(win_runner), "--json")
            self.assertEqual(doc_missing.returncode, 0, doc_missing.stdout + doc_missing.stderr)
            rep_missing = json.loads(doc_missing.stdout)
            self.assertEqual(rep_missing["status"], "warnings")
            checks_missing = {c["id"]: c for c in rep_missing["checks"]}
            self.assertEqual(checks_missing["compat.vicehook"]["status"], "warn")
            self.assertIn("vh_mod.asi", checks_missing["compat.vicehook"]["message"])

            # Corrupt ViceHook.dll is flagged as an error
            (win_runner / "ViceHook.dll").write_bytes(b"not a pe binary")
            doc_bad = run_cli("doctor", "--platform", "windows", "--target", str(win_runner), "--json")
            self.assertEqual(doc_bad.returncode, 1, doc_bad.stdout + doc_bad.stderr)
            rep_bad = json.loads(doc_bad.stdout)
            checks_bad = {c["id"]: c for c in rep_bad["checks"]}
            self.assertEqual(checks_bad["compat.vicehook"]["status"], "error")

            # Linux ScriptHook-VI .so plugin is also classified as supported compat layer
            lin_runner = root / "lin_runner"
            (lin_runner / "plugins").mkdir(parents=True)
            (lin_runner / "profiles").mkdir(parents=True)
            (lin_runner / "scripts").mkdir(parents=True)
            (lin_runner / "libvise_core.so").write_bytes(build_minimal_elf64(["vise_core_bootstrap_utf8"]))
            (lin_runner / "profiles" / "1.0.2.1.json").write_bytes(sample_profile_bytes())
            (lin_runner / "profiles" / "natives.1.0.2.1.json").write_bytes(sample_natives_bytes())
            (lin_runner / "plugins" / "shvi_mod.so").write_bytes(build_minimal_elf64(["shvi_plugin_load"]))
            doc_lin = run_cli("doctor", "--platform", "linux", "--target", str(lin_runner), "--json")
            self.assertEqual(doc_lin.returncode, 0, doc_lin.stdout + doc_lin.stderr)
            rep_lin = json.loads(doc_lin.stdout)
            self.assertEqual(rep_lin["status"], "healthy", rep_lin["checks"])
            lin_by_name = {p["name"]: p for p in rep_lin["plugins"]}
            self.assertEqual(lin_by_name["shvi_mod.so"]["compat_layer"], "scripthook-vi")
            self.assertEqual(
                {c["id"]: c for c in rep_lin["checks"]}["plugin.shvi_mod.so"]["status"],
                "ok",
            )

    def test_install_autodetects_americas_launcher_custom_runners_dir(self) -> None:
        with tempfile.TemporaryDirectory() as tmp:
            root = Path(tmp).resolve()
            bundle = root / "bundle.zip"
            self._create_windows_bundle_zip(bundle)
            local_app = root / "local"
            al_dir = local_app / "AmericasLauncher"
            al_dir.mkdir(parents=True)
            custom_runners = root / "CustomRunners"
            vodka_dir = custom_runners / "sources" / "vodka"
            vodka_dir.mkdir(parents=True)
            (vodka_dir / "vodka.exe").write_bytes(b"stub")
            (al_dir / "config.json").write_text(
                json.dumps({"CustomRunnersDir": str(custom_runners)}),
                encoding="utf-8",
            )

            env = dict(os.environ, APPDATA=str(root / "roaming"), LOCALAPPDATA=str(local_app))
            res = run_cli("install", "--platform", "windows", "--bundle", str(bundle), "--dry-run", "--json", env=env)
            self.assertEqual(res.returncode, 0, res.stdout + res.stderr)
            report = json.loads(res.stdout)
            self.assertEqual(Path(report["target"]).resolve(), vodka_dir.resolve())

    def _make_vicehook_bundle_zip(
        self, bundle_zip: Path, version: str = "0.5.0", extra_files: Optional[Dict[str, bytes]] = None
    ) -> bytes:
        vh_bytes = build_minimal_pe64(
            ["scriptRegister", "nativeCall", "vise_compat_vicehook_init", f"vh_v{version}"]
        )
        files = {
            "xinput1_4.dll": build_minimal_pe64(["XInputGetState"]),
            "vise_core.dll": build_minimal_pe64(["vise_core_bootstrap"]),
            "ViceHook.dll": vh_bytes,
            "plugins/vise-luau.asi": build_minimal_pe64(["vise_plugin_init", "vise_luau_watch_directory"]),
            "profiles/1.0.2.1.json": sample_profile_bytes(),
            "profiles/natives.1.0.2.1.json": sample_natives_bytes(),
        }
        files.update(extra_files or {})
        sums = "".join(
            f"{hashlib.sha256(data).hexdigest()}  {rel}\n" for rel, data in sorted(files.items())
        ).encode("utf-8")
        with zipfile.ZipFile(bundle_zip, "w") as zf:
            for rel, data in files.items():
                zf.writestr(f"VISE-Runner-Bundle-{version}-windows-x64/{rel}", data)
            zf.writestr(f"VISE-Runner-Bundle-{version}-windows-x64/SHA256SUMS.txt", sums)
        return vh_bytes

    def test_kerosene_upgrade_preserves_menu_and_reload_keys_and_replaces_loaders(self) -> None:
        with tempfile.TemporaryDirectory() as tmp:
            root = Path(tmp)
            runner = root / "runner"
            plugins = runner / "plugins"
            plugins.mkdir(parents=True)
            (runner / "larp-amd.exe").touch()
            (runner / "xinput1_4.dll").write_bytes(b"foreign proxy")
            (runner / "ViceHook.dll").write_bytes(b"foreign bridge")
            stale = build_minimal_pe64(["scriptRegister", "nativeCall", "vise_compat_vicehook_init", "old"])
            (plugins / "ViceHook.dll").write_bytes(stale)
            (plugins / "Kerosene.asi").write_bytes(build_minimal_pe64([], imports=["ViceHook.dll"]))
            settings = b'{"ui":{"toggle_vk":116}}'
            (plugins / "vise-menu-settings.json").write_bytes(settings)
            (runner / "ViceHook.ini").write_bytes(b"[keys]\r\nconsole_key=192\r\n")
            bundle = root / "bundle.zip"
            menu = build_minimal_pe64(["vise_plugin_init"])
            bridge = self._make_vicehook_bundle_zip(bundle, extra_files={
                "plugins/vise-menu.asi": menu,
                "ViceHook.ini": b"[keys]\r\nreload_key=45\r\n",
            })
            args = ("install", "--bundle", str(bundle), "--target", str(runner), "--platform", "windows")
            result = run_cli(*args)
            self.assertEqual(result.returncode, 0, result.stdout + result.stderr)
            self.assertEqual((runner / "ViceHook.dll").read_bytes(), bridge)
            self.assertFalse((plugins / "ViceHook.dll").exists())
            self.assertEqual((runner / "xinput1_4.dll").read_bytes(), build_minimal_pe64(["XInputGetState"]))
            self.assertEqual((plugins / "vise-menu.asi").read_bytes(), menu)
            self.assertEqual((plugins / "vise-menu-settings.json").read_bytes(), settings)
            self.assertEqual((runner / "ViceHook.ini").read_bytes(), b"[keys]\r\nreload_key=145\r\nconsole_key=192\r\n")
            custom = b"[keys]\r\nreload_key=120\r\n"
            (runner / "ViceHook.ini").write_bytes(custom)
            result = run_cli(*args)
            self.assertEqual(result.returncode, 0, result.stdout + result.stderr)
            self.assertEqual((runner / "ViceHook.ini").read_bytes(), custom)
            result = run_cli("uninstall", "--target", str(runner))
            self.assertEqual(result.returncode, 0, result.stdout + result.stderr)
            self.assertEqual((runner / "ViceHook.dll").read_bytes(), b"foreign bridge")
            self.assertEqual((runner / "xinput1_4.dll").read_bytes(), b"foreign proxy")
            self.assertEqual((plugins / "ViceHook.dll").read_bytes(), stale)
            self.assertEqual((runner / "ViceHook.ini").read_bytes(), custom)

    def test_external_mods_vicehook_coexistence_omits_root_bridge_and_uninstalls_cleanly(self) -> None:
        mod = self._load_manager()
        with tempfile.TemporaryDirectory() as tmp:
            root = Path(tmp).resolve()
            bundle = root / "bundle-0.5.0.zip"
            self._make_vicehook_bundle_zip(bundle, "0.5.0")

            vodka_dir = root / "vodka_runner"
            (vodka_dir / "mods").mkdir(parents=True)
            (vodka_dir / "vodka.exe").write_bytes(b"MZ-stub")
            ext_vh_bytes = build_minimal_pe64(["scriptRegister", "nativeCall"])
            (vodka_dir / "mods" / "ViceHook.dll").write_bytes(ext_vh_bytes)
            kerosene_bytes = build_minimal_pe64([], imports=["KERNEL32.dll", "ViceHook.dll"])
            (vodka_dir / "mods" / "Kerosene.asi").write_bytes(kerosene_bytes)

            res_ins = run_cli(
                "install", "--platform", "windows", "--target", str(vodka_dir), "--bundle", str(bundle), "--json"
            )
            self.assertEqual(res_ins.returncode, 0, res_ins.stdout + res_ins.stderr)
            ins_payload = json.loads(res_ins.stdout)
            self.assertEqual(ins_payload["verified_checksums"], 6)
            self.assertFalse((vodka_dir / "ViceHook.dll").exists())
            self.assertEqual((vodka_dir / "mods" / "ViceHook.dll").read_bytes(), ext_vh_bytes)
            self.assertIn(
                ("skip", "ViceHook.dll"),
                [(a["action"], a["path"]) for a in ins_payload["actions"]],
            )

            manifest = json.loads((vodka_dir / mod.MANIFEST_FILE_NAME).read_text(encoding="utf-8"))
            tracked_paths = {entry["path"] for entry in manifest["files"]}
            self.assertNotIn("ViceHook.dll", tracked_paths)

            res_doc = run_cli("doctor", "--platform", "windows", "--target", str(vodka_dir), "--json")
            self.assertEqual(res_doc.returncode, 0, res_doc.stdout + res_doc.stderr)
            doc_rep = json.loads(res_doc.stdout)
            self.assertEqual(doc_rep["status"], "healthy", doc_rep["checks"])
            checks_by_id = {c["id"]: c for c in doc_rep["checks"]}
            self.assertEqual(checks_by_id["compat.vicehook"]["status"], "ok")
            self.assertEqual(
                checks_by_id["compat.vicehook"]["message"],
                "External mods/ViceHook.dll detected; root VISE ViceHook bridge omitted for clean coexistence",
            )
            self.assertEqual(checks_by_id["manifest.integrity"]["status"], "ok")

            # Dropping a ViceHook-importing .asi into plugins/ while root ViceHook.dll is omitted triggers a doctor warning
            vh_plugin = vodka_dir / "plugins" / "my_vh_mod.asi"
            vh_plugin.write_bytes(build_minimal_pe64([], imports=["KERNEL32.dll", "ViceHook.dll"]))
            res_doc_warn = run_cli("doctor", "--platform", "windows", "--target", str(vodka_dir), "--json")
            self.assertEqual(res_doc_warn.returncode, 0, res_doc_warn.stdout + res_doc_warn.stderr)
            rep_warn = json.loads(res_doc_warn.stdout)
            self.assertEqual(rep_warn["status"], "warnings")
            warn_checks = {c["id"]: c for c in rep_warn["checks"]}
            self.assertEqual(warn_checks["compat.vicehook"]["status"], "warn")
            self.assertIn("my_vh_mod.asi", warn_checks["compat.vicehook"]["message"])
            self.assertIn("mods/ViceHook.dll", warn_checks["compat.vicehook"]["message"])
            vh_plugin.unlink()

            # Uninstall removes VISE cleanly without touching mods/ViceHook.dll or mods/Kerosene.asi
            res_un = run_cli("uninstall", "--target", str(vodka_dir), "--json")
            self.assertEqual(res_un.returncode, 0, res_un.stdout + res_un.stderr)
            self.assertFalse((vodka_dir / "vise_core.dll").exists())
            self.assertFalse((vodka_dir / "xinput1_4.dll").exists())
            self.assertFalse((vodka_dir / mod.MANIFEST_FILE_NAME).exists())
            self.assertEqual((vodka_dir / "mods" / "ViceHook.dll").read_bytes(), ext_vh_bytes)
            self.assertEqual((vodka_dir / "mods" / "Kerosene.asi").read_bytes(), kerosene_bytes)

    def test_install_writes_root_vicehook_when_plugins_import_it_or_no_mods_vicehook(self) -> None:
        mod = self._load_manager()
        with tempfile.TemporaryDirectory() as tmp:
            root = Path(tmp).resolve()
            bundle = root / "bundle-0.5.0.zip"
            expected_vh_bytes = self._make_vicehook_bundle_zip(bundle, "0.5.0")

            # Case 1: mods/ViceHook.dll exists AND plugins/my_vh_mod.asi imports ViceHook.dll -> install root ViceHook.dll
            with_vh_plugin = root / "runner_with_vh_plugin"
            (with_vh_plugin / "mods").mkdir(parents=True)
            (with_vh_plugin / "plugins").mkdir(parents=True)
            ext_vh_bytes = build_minimal_pe64(["scriptRegister", "nativeCall"])
            (with_vh_plugin / "mods" / "ViceHook.dll").write_bytes(ext_vh_bytes)
            (with_vh_plugin / "plugins" / "my_vh_mod.asi").write_bytes(
                build_minimal_pe64([], imports=["KERNEL32.dll", "ViceHook.dll"])
            )
            res_a = run_cli(
                "install", "--platform", "windows", "--target", str(with_vh_plugin), "--bundle", str(bundle), "--json"
            )
            self.assertEqual(res_a.returncode, 0, res_a.stdout + res_a.stderr)
            self.assertEqual((with_vh_plugin / "ViceHook.dll").read_bytes(), expected_vh_bytes)
            self.assertEqual((with_vh_plugin / "mods" / "ViceHook.dll").read_bytes(), ext_vh_bytes)
            manifest_a = json.loads((with_vh_plugin / mod.MANIFEST_FILE_NAME).read_text(encoding="utf-8"))
            tracked_a = {entry["path"]: entry["sha256"] for entry in manifest_a["files"]}
            self.assertEqual(tracked_a.get("ViceHook.dll"), hashlib.sha256(expected_vh_bytes).hexdigest())
            warning = next(action for action in json.loads(res_a.stdout)["actions"] if action["action"] == "warn")
            self.assertIn("my_vh_mod.asi", warning["detail"])
            self.assertIn("load order", warning["detail"])
            doc_a = json.loads(
                run_cli("doctor", "--platform", "windows", "--target", str(with_vh_plugin), "--json").stdout
            )
            self.assertEqual(doc_a["status"], "warnings", doc_a["checks"])

            # Case 2: Normal runner without mods/ViceHook.dll -> install root ViceHook.dll as usual
            normal_runner = root / "normal_runner"
            res_b = run_cli(
                "install", "--platform", "windows", "--target", str(normal_runner), "--bundle", str(bundle), "--json"
            )
            self.assertEqual(res_b.returncode, 0, res_b.stdout + res_b.stderr)
            self.assertEqual((normal_runner / "ViceHook.dll").read_bytes(), expected_vh_bytes)
            doc_b = json.loads(
                run_cli("doctor", "--platform", "windows", "--target", str(normal_runner), "--json").stdout
            )
            self.assertEqual(doc_b["status"], "healthy", doc_b["checks"])


    def test_external_vicehook_with_bundled_or_indirect_importers(self) -> None:
        with tempfile.TemporaryDirectory() as tmp:
            root = Path(tmp)
            for case in ("incoming", "disabled", "custom", "invalid_external"):
                with self.subTest(case=case):
                    runner = root / case
                    (runner / "mods").mkdir(parents=True)
                    (runner / "vodka.exe").write_bytes(b"MZ-stub")
                    external = build_minimal_pe64(["scriptRegister", "nativeCall"])
                    (runner / "mods" / "ViceHook.dll").write_bytes(
                        b"invalid" if case == "invalid_external" else external
                    )
                    files = {}
                    if case in ("incoming", "disabled"):
                        plugin = build_minimal_pe64([], imports=["ViceHook.dll"])
                        files["plugins/importer.asi"] = plugin
                        if case == "disabled":
                            disabled = runner / "plugins" / ".disabled"
                            disabled.mkdir(parents=True)
                            (disabled / "importer.asi").write_bytes(plugin)
                    elif case == "custom":
                        (runner / "custom_plugins").mkdir()
                        (runner / "custom_plugins" / "importer.asi").write_bytes(
                            build_minimal_pe64([], imports=["Helper.dll"])
                        )
                        (runner / "Helper.dll").write_bytes(
                            build_minimal_pe64([], imports=["VICEHOOK.DLL"])
                        )
                        files["vise.ini"] = b"[vise]\nplugins_dir = custom_plugins\n"
                    bundle = root / f"{case}.zip"
                    self._make_vicehook_bundle_zip(bundle, extra_files=files)
                    result = run_cli(
                        "install", "--platform", "windows", "--target", str(runner),
                        "--bundle", str(bundle), "--json",
                    )
                    self.assertEqual(result.returncode, 0, result.stdout + result.stderr)
                    self.assertEqual((runner / "ViceHook.dll").exists(), case != "disabled")
                    warnings = [a for a in json.loads(result.stdout)["actions"] if a["action"] == "warn"]
                    self.assertEqual(bool(warnings), case in ("incoming", "custom"))
                    if warnings:
                        self.assertIn("importer.asi", warnings[0]["detail"])

    def test_install_autodetects_pengvin_and_linux_runners(self) -> None:
        with tempfile.TemporaryDirectory() as tmp:
            root = Path(tmp).resolve()
            linux_tar = root / "VISE-Linux-Runner-Bundle-0.5.0-linux-x64.tar.gz"
            self._create_linux_bundle_tar(linux_tar)
            win_zip = root / "VISE-Runner-Bundle-0.5.0-windows-x64.zip"
            self._create_windows_bundle_zip(win_zip)

            fake_home = root / "home"
            fake_home.mkdir()
            base_env = dict(
                os.environ,
                HOME=str(fake_home),
                XDG_DATA_HOME=str(fake_home / ".local" / "share"),
                APPDATA=str(root / "empty-roaming"),
                LOCALAPPDATA=str(root / "empty-local"),
                VISE_SKIP_SYSTEM_SCAN="1",
            )
            base_env.pop("PENGVIN_DIR", None)
            base_env.pop("VISE_LINUX_RUNNERS_DIR", None)

            # 1. Native Linux PengVIn under ~/Games/PengVIn/bin/pengvin
            pengvin_bin_dir = fake_home / "Games" / "PengVIn" / "bin"
            pengvin_bin_dir.mkdir(parents=True)
            pengvin_bin = pengvin_bin_dir / "pengvin"
            pengvin_bin.write_bytes(b"\x7fELF-stub")

            res = run_cli(
                "install", "--bundle", str(linux_tar), "--platform", "auto", "--dry-run", "--json",
                env=base_env,
            )
            self.assertEqual(res.returncode, 0, res.stdout + res.stderr)
            payload = json.loads(res.stdout)
            self.assertEqual(Path(payload["target"]), pengvin_bin_dir)
            self.assertEqual(payload["platform"], "linux")
            self.assertIsNotNone(payload["pengvin"])
            self.assertEqual(payload["pengvin"]["mode"], "native")

            # Passing the PengVIn root folder redirects into bin/ automatically.
            res_redir = run_cli(
                "install", "--target", str(pengvin_bin_dir.parent), "--bundle", str(linux_tar),
                "--dry-run", "--json", env=base_env,
            )
            self.assertEqual(res_redir.returncode, 0, res_redir.stdout + res_redir.stderr)
            self.assertEqual(Path(json.loads(res_redir.stdout)["target"]), pengvin_bin_dir)

            # Adding a second Linux runner triggers multi-runner disambiguation.
            xmem_dir = fake_home / "opt" / "xmem"
            xmem_dir.mkdir(parents=True)
            (xmem_dir / "xmem").write_bytes(b"\x7fELF-stub")
            res_multi = run_cli(
                "install", "--bundle", str(linux_tar), "--platform", "linux", "--dry-run",
                env=base_env,
            )
            self.assertNotEqual(res_multi.returncode, 0)
            self.assertIn("Multiple runner folders found", res_multi.stderr)
            self.assertIn(str(pengvin_bin_dir), res_multi.stderr)
            self.assertIn(str(xmem_dir), res_multi.stderr)

            # Clean up ~/Games/PengVIn and ~/opt/xmem, then test PENGVIN_DIR + Rust Linux target layout.
            shutil.rmtree(fake_home / "Games")
            shutil.rmtree(fake_home / "opt")

            custom_pengvin = root / "custom-pengvin-linux"
            rust_linux_rel = custom_pengvin / "target" / "x86_64-unknown-linux-gnu" / "release"
            rust_linux_rel.mkdir(parents=True)
            (rust_linux_rel / "pengvin-linux").write_bytes(b"\x7fELF-stub")
            env_pengvin_dir = dict(base_env, PENGVIN_DIR=str(custom_pengvin))
            res_env = run_cli(
                "install", "--bundle", str(linux_tar), "--platform", "linux", "--dry-run", "--json",
                env=env_pengvin_dir,
            )
            self.assertEqual(res_env.returncode, 0, res_env.stdout + res_env.stderr)
            self.assertEqual(Path(json.loads(res_env.stdout)["target"]), rust_linux_rel)

            # 2. Proton/Wine PengVIn layout: run.sh + target/x86_64-pc-windows-msvc/release/victory.exe
            proton_pengvin = root / "PengVIn-Proton"
            proton_rel = proton_pengvin / "target" / "x86_64-pc-windows-msvc" / "release"
            proton_rel.mkdir(parents=True)
            (proton_pengvin / "run.sh").write_text(
                "#!/usr/bin/env bash\n# PengVIn Proton launcher\n", encoding="utf-8"
            )
            (proton_rel / "victory.exe").write_bytes(b"MZ-stub")

            env_proton = dict(base_env, PENGVIN_DIR=str(proton_pengvin))
            res_proton = run_cli(
                "install", "--bundle", str(win_zip), "--platform", "auto", "--dry-run", "--json",
                env=env_proton,
            )
            self.assertEqual(res_proton.returncode, 0, res_proton.stdout + res_proton.stderr)
            proton_payload = json.loads(res_proton.stdout)
            self.assertEqual(Path(proton_payload["target"]), proton_rel)
            self.assertEqual(proton_payload["platform"], "windows")
            self.assertIsNotNone(proton_payload["pengvin"])
            self.assertEqual(proton_payload["pengvin"]["mode"], "proton")
            self.assertIn("WINEDLLOVERRIDES=", proton_payload["pengvin"]["launch_hint"])
            self.assertIn("xinput1_4=n,b", proton_payload["pengvin"]["launch_hint"])

    def test_doctor_and_install_pengvin_guidance_and_mode_mismatch(self) -> None:
        with tempfile.TemporaryDirectory() as tmp:
            root = Path(tmp).resolve()
            linux_tar = root / "VISE-Linux-Runner-Bundle-0.5.0-linux-x64.tar.gz"
            self._create_linux_bundle_tar(linux_tar)
            win_zip = root / "VISE-Runner-Bundle-0.5.0-windows-x64.zip"
            self._create_windows_bundle_zip(win_zip)

            # Case 1: Native Linux PengVIn install + doctor
            native_root = root / "PengVIn"
            native_root.mkdir()
            (native_root / "pengvin").write_bytes(b"\x7fELF-stub")
            (native_root / "pengvin.toml").write_text("[runner]\n", encoding="utf-8")

            res_native = run_cli(
                "install", "--target", str(native_root), "--bundle", str(linux_tar), "--platform", "auto"
            )
            self.assertEqual(res_native.returncode, 0, res_native.stdout + res_native.stderr)
            self.assertIn("./pengvin", res_native.stdout)
            self.assertIn("LD_PRELOAD=", res_native.stdout)

            doc_native_res = run_cli("doctor", "--target", str(native_root), "--platform", "auto", "--json")
            self.assertEqual(doc_native_res.returncode, 0, doc_native_res.stdout + doc_native_res.stderr)
            doc_native = json.loads(doc_native_res.stdout)
            self.assertEqual(doc_native["platform"], "linux")
            self.assertEqual(doc_native["status"], "healthy", doc_native["checks"])
            self.assertEqual(doc_native["runner"]["pengvin"]["mode"], "native")
            pengvin_chk = next(c for c in doc_native["checks"] if c["id"] == "runner.pengvin")
            self.assertEqual(pengvin_chk["status"], "ok")
            self.assertIn("LD_PRELOAD=", pengvin_chk["message"])

            # Mode mismatch: running doctor --platform windows on native Linux PengVIn warns cleanly.
            doc_native_mismatch = json.loads(
                run_cli("doctor", "--target", str(native_root), "--platform", "windows", "--json").stdout
            )
            mismatch_chk = next(c for c in doc_native_mismatch["checks"] if c["id"] == "runner.pengvin")
            self.assertEqual(mismatch_chk["status"], "warn")
            self.assertIn("VISE-Linux-Runner-Bundle", mismatch_chk["fix"])

            # Case 2: Proton/Wine PengVIn install + doctor
            proton_root = root / "PengVIn-Wine"
            proton_rel = proton_root / "target" / "x86_64-pc-windows-msvc" / "release"
            proton_rel.mkdir(parents=True)
            (proton_root / "run.sh").write_text(
                "#!/usr/bin/env bash\n# PengVIn Proton runner\n", encoding="utf-8"
            )
            (proton_rel / "pengvin.exe").write_bytes(b"MZ-stub")

            res_proton = run_cli(
                "install", "--target", str(proton_root), "--bundle", str(win_zip), "--platform", "auto"
            )
            self.assertEqual(res_proton.returncode, 0, res_proton.stdout + res_proton.stderr)
            self.assertIn("PengVIn (Proton/Wine) launch hint:", res_proton.stdout)
            self.assertIn("xinput1_4=n,b", res_proton.stdout)

            doc_proton_res = run_cli("doctor", "--target", str(proton_root), "--platform", "auto", "--json")
            self.assertEqual(doc_proton_res.returncode, 0, doc_proton_res.stdout + doc_proton_res.stderr)
            doc_proton = json.loads(doc_proton_res.stdout)
            self.assertEqual(doc_proton["platform"], "windows")
            self.assertTrue(doc_proton["redirected"])
            self.assertEqual(doc_proton["status"], "healthy", doc_proton["checks"])
            self.assertEqual(doc_proton["runner"]["pengvin"]["mode"], "proton")
            proton_chk = next(c for c in doc_proton["checks"] if c["id"] == "runner.pengvin")
            self.assertEqual(proton_chk["status"], "ok")
            self.assertIn("./run.sh play", proton_chk["message"])

            # Mode mismatch: running doctor --platform linux on Proton PengVIn warns cleanly.
            doc_proton_mismatch = json.loads(
                run_cli("doctor", "--target", str(proton_root), "--platform", "linux", "--json").stdout
            )
            pm_chk = next(c for c in doc_proton_mismatch["checks"] if c["id"] == "runner.pengvin")
            self.assertEqual(pm_chk["status"], "warn")
            self.assertIn("VISE-Runner-Bundle", pm_chk["fix"])

    def test_install_vise_sh_end_to_end_on_pengvin(self) -> None:
        bash_bin: Optional[str] = None
        if os.name == "nt":
            for candidate in (
                r"C:\Program Files\Git\bin\bash.exe",
                r"C:\Program Files\Git\usr\bin\bash.exe",
            ):
                if os.path.isfile(candidate):
                    bash_bin = candidate
                    break
        else:
            bash_bin = shutil.which("bash")

        if not bash_bin:
            self.skipTest("bash not available for Install-VISE.sh end-to-end test")

        installer_src = SCRIPT_DIR / "Install-VISE.sh"
        self.assertTrue(installer_src.is_file(), "scripts/Install-VISE.sh missing")
        syntax = subprocess.run([bash_bin, "-n", str(installer_src)], capture_output=True, text=True)
        self.assertEqual(syntax.returncode, 0, syntax.stdout + syntax.stderr)

        with tempfile.TemporaryDirectory() as tmp:
            root = Path(tmp).resolve()
            tar_path = root / "VISE-Linux-Runner-Bundle-0.5.0-linux-x64.tar.gz"
            self._create_linux_bundle_tar(tar_path)

            bundle_dir = root / "extracted-bundle"
            bundle_dir.mkdir()
            with tarfile.open(tar_path, "r:gz") as tf:
                if sys.version_info >= (3, 12):
                    tf.extractall(bundle_dir, filter="data")
                else:
                    tf.extractall(bundle_dir)
            extracted_root = next(bundle_dir.iterdir())
            tools_dir = extracted_root / "tools"
            tools_dir.mkdir(exist_ok=True)
            shutil.copy2(CLI_PATH, tools_dir / "vise-manage.py")
            shutil.copy2(installer_src, extracted_root / "Install-VISE.sh")

            pengvin_root = root / "PengVIn (Test)"
            pengvin_bin_dir = pengvin_root / "bin"
            pengvin_bin_dir.mkdir(parents=True)
            (pengvin_bin_dir / "pengvin").write_bytes(b"\x7fELF-stub")

            install_sh = str(extracted_root / "Install-VISE.sh")
            res_install = subprocess.run(
                [bash_bin, install_sh, "--install", str(pengvin_root)],
                capture_output=True,
                text=True,
            )
            self.assertEqual(res_install.returncode, 0, res_install.stdout + res_install.stderr)
            self.assertTrue((pengvin_bin_dir / "libvise_core.so").is_file())
            self.assertTrue((pengvin_bin_dir / "plugins" / "libvise-luau.so").is_file())
            self.assertTrue((pengvin_bin_dir / "vise.ini").is_file())

            res_doc = subprocess.run(
                [bash_bin, install_sh, "--doctor", str(pengvin_root), "--json"],
                capture_output=True,
                text=True,
            )
            self.assertEqual(res_doc.returncode, 0, res_doc.stdout + res_doc.stderr)
            doc_data = json.loads(res_doc.stdout)
            self.assertEqual(doc_data["status"], "healthy", doc_data["checks"])
            self.assertEqual(doc_data["runner"]["pengvin"]["mode"], "native")

            res_uninst = subprocess.run(
                [bash_bin, install_sh, "--uninstall", str(pengvin_root)],
                capture_output=True,
                text=True,
            )
            self.assertEqual(res_uninst.returncode, 0, res_uninst.stdout + res_uninst.stderr)
            self.assertFalse((pengvin_bin_dir / "libvise_core.so").exists())
            self.assertTrue((pengvin_bin_dir / "pengvin").is_file())


if __name__ == "__main__":
    unittest.main(verbosity=2)
