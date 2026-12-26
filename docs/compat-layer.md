# ViceHook & ScriptHook-VI Compatibility Layer

VISE includes an official, clean-room MIT compatibility layer so existing **ViceHook** and **ScriptHook-VI** `.asi` plugins can load and run inside VISE without rewriting them, alongside clean-room C/C++ compatibility SDK headers (`sdk/compat/`) for mod authors who want to recompile directly against VISE.

> **Scope note:** Standalone no-loader `xinput1_4.dll` proxy chaining is out of scope. This compatibility layer targets `.asi` plugins loaded by VISE's runtime (`vise_core.dll` and offline hosts).

---

## Quick Start for Players

### Running ScriptHook-VI `.asi` plugins
1. Drop the ScriptHook-VI `.asi` plugin into VISE's `plugins/` folder (no extra DLLs required).
2. VISE's `PluginManager` detects the `shvi_plugin_load` export automatically, creates an isolated VISE ABI 1.4 session for the plugin, passes a complete ABI `1.14` `shvi_api` function table, and invokes `shvi_plugin_unload` on reload or shutdown.
3. Hot-reload (shadow copy) and VISE fault isolation work automatically for ScriptHook-VI plugins.

### Running ViceHook `.asi` plugins
1. Place VISE's clean-room **`ViceHook.dll`** (built by target `vise_compat_vicehook`) in one of:
   - the VISE root folder (next to `vise_core.dll`),
   - `<vise_root>/compat/ViceHook.dll`, or
   - `<vise_root>/plugins/ViceHook.dll`.
2. Put ViceHook `.asi` mods in `plugins/`. The startup scan also accepts `.dll` mods that import `ViceHook.dll` directly.
3. VISE normally binds its bridge before loading mods. If upstream `ViceHook.dll` loaded first, VISE delegates compatible named imports to it and skips mods already resident under the same filename. Check `vise.log` for the provider and any rejected imports. See [provider checks and ordinal compatibility](../compat/vicehook/README.md#loading-with-upstream-vicehook).

---

## Offline bundled Kerosene

Windows runner bundles install Kerosene with no GitHub download at runtime. [`packaging/kerosene.json`](../packaging/kerosene.json) pins the tested `ACDevkit/Kerosene` release (`v0.15.0-alpha`, MIT, ViceHook ABI `0.34.0`) and its SHA-256. The release build downloads that asset once, rejects a hash mismatch, strips `ViceHook.dll`, `xinput1_4.dll`, `SDL3.dll`, and the self-updater, and packs the rest as `optional/kerosene.zip` beside `licenses/Kerosene.txt`.

`Install-VISE.cmd` reads only that zip (or a local `-KeroseneZip` path). An `http://` or `https://` Kerosene URL is refused. The trainer picker offers **VISE Menu**, **Kerosene + VISE Menu**, **Kerosene only**, and **None**. Kerosene choices extract `plugins/Kerosene.asi` and `plugins/Kerosene/`, then bind those plugins to VISE's `ViceHook.dll` bridge so the pinned Kerosene build cannot drift ahead of the bridge. The installer writes `ViceHook.ini` with `reload_key=145` (Scroll Lock): Kerosene keeps `F4`, and VISE Menu keeps `Insert` on a fresh install.

## `enable_overlay = true`

ViceHook and Kerosene paint through VISE's DX12 overlay. `[vise]` in `vise.ini` must set `enable_overlay = true`. A new install writes that value. With `enable_overlay = false`, a ViceHook draw is skipped, `vise.log` records one warning, and `vise-manage doctor` warns when an enabled plugin imports `ViceHook.dll`.

## Runner troubleshooting

These loaders fight VISE's bridge or its present hook. See [Runner integration](runner-integration.md#7-offline-kerosene-overlays-and-runner-troubleshooting) for the same table next to the staging steps.

| What you see | Cause | What to do |
| :--- | :--- | :--- |
| VODKA **Native mods** is on and VISE plugins never load, or an old menu still opens | **Native mods** drives VODKA's separate `mods/` loader. It does not host VISE's `plugins/` and `scripts/`. A leftover `bin\ViceHook.dll` or `bin\ViceMenu.asi` binds ahead of VISE's bridge. | Manage VISE from **Mods → VISE**. Leave **Native mods** for loose `mods/` files. Move `bin\ViceHook.dll` and `bin\ViceMenu.asi` out of `bin\` before launch. If `%APPDATA%\app.skuza.vodka\launcher-config.json` points at another folder, Play will not load this install. |
| F4 and Insert open Bogdy Menu, or those files return after every launch | VIctory-Bogdy Launcher's **Mods** tab re-copies `mods/BogdyMenu.asi` and its own `mods/ViceHook.dll` while Bogdy Menu stays enabled. The marker is `.victory-launcher-bogdy-menu.txt` or the cache at `%LOCALAPPDATA%\VIctoryBogdy\mods\menu-bogdy`. Those files take F4 and Insert. | Turn **Bogdy Menu** off before Play. Interactive `Install-VISE.cmd` offers to move `mods/ViceHook.dll`, `mods/BogdyMenu.asi`, `mods/BogdyMenu`, and the marker into `mods_disabled_external/`. A non-interactive install needs `--disable-bundled-vicehook` (the same flag on `vise-manage install`). |
| PengVIn Mods Manager starts the game and VISE is absent | The Mods Manager launch is separate from VISE's attach path. A Proton `run.sh` tree needs the Windows bundle and `xinput1_4` overrides. A native ELF tree needs `LD_PRELOAD` on the runner process. Mixing them loads the wrong runtime. | Proton: `./run.sh play 'WINEDLLOVERRIDES=mmdevapi=b;d3dcompiler_47=n,b;xinput1_4=n,b;winemenubuilder.exe=d'` from the Windows bundle. Native ELF: `./run-with-vise.sh`, or `LD_PRELOAD="$PWD/libvise_core.so"` on the final `./pengvin` or `./xmem` only, from the Linux bundle. Do not export `LD_PRELOAD` into the Mods Manager's helper processes. `vise-manage doctor` warns when the bundle platform and the PengVIn mode disagree. |
| PengVIn launcher says `Built for an old PengVIn` after importing `libvise-luau.so` | PengVIn's plugin UI is a different ABI from VISE's `LD_PRELOAD` runtime. `libvise_core.so` and `plugins/libvise-luau.so` are not launcher plugins. | Remove the `.so` from the launcher plugin list and from `mods/`. Install the Linux bundle with `./Install-VISE.sh --install` (or `--game-dir` / `--pengvin`) and launch with `./run-with-vise.sh`. |
| VISE Menu is invisible, or the frame rate collapses, with ReShade | ReShade wraps DXGI and takes a separate D3D11 device, swap chain, or window. | VISE Menu detects ReShade (a loaded module, ReShade exports on `dxgi.dll` / `d3d12.dll` / `d3d11.dll`, or a runner-dir proxy plus `ReShade.ini` / `ReShade.log`) and switches to the in-process DX12 overlay (`OverlayDx12`). Force that path with `VISE_MENU_OVERLAY=dx12`. `VISE_MENU_OVERLAY=d3d11` is the manual override when ReShade is absent. Keep `enable_overlay = true` so Kerosene can still draw. |
| The process dies inside Present with NVIDIA Streamline loaded | Streamline proxies `Present` and `Present1`. A hook that composites on every entry recurses until the stack overflows. | VISE counts Present depth on the calling thread. A nested Present, including Present calling Present1, skips a second overlay pass. A proxy cycle at depth 8 returns `S_OK`. `Present1` and `ResizeBuffers1` stay unhooked when they share a vtable slot with `Present` or `ResizeBuffers`, or when that slot already points at the detour. |

---

## Architecture Overview

Both bridges are implemented from scratch in MIT-licensed C++20. The ViceHook bridge uses VISE Core ABI 1.6 and the ScriptHook-VI bridge uses ABI 1.4 (`vise.h`).

| Subsystem | VISE Core service | ViceHook Bridge (`ViceHook.dll`) | ScriptHook-VI Bridge (`ShviPluginBridge`) |
| :--- | :--- | :--- | :--- |
| Script Fibers | `register_script` / `unregister_script` / `script_wait` | `scriptRegister`, `scriptRegisterAdditionalThread`, `scriptUnregister`, `scriptWait` (`WAIT`) — loader-lock safe queue drained on script tick | `script_register`, `module_unregister`, `script_wait` |
| Per-Frame Ticks | `register_tick` / `unregister_tick` | Internal housekeeping tick | `tick_register`, `module_unregister` |
| Natives | `invoke_native`, `resolve_native_name`, `NativeRegistry` | `nativeInit`, `nativePush64`, `nativeCall`, `nativeExists` (64-bit GTA VI hashes) | `native_init`, `native_push64`, `native_call`, `native_exists` (raw 64-bit hashes, `0x5649... \| atStringHash(name)` engine hashes via `NativeRegistry::find_hash_by_joaat`, plus pure `STRING_HASH`) |
| Keyboard & Pad | `register_key` / `unregister_key` | `keyboardHandlerRegister`, `keyboardHandlerUnregister` (full Win32 transition flags), `blockGameInput`, `getPadState` (dynamic XInput merge) | `keyboard_register`, `input_block` |
| 2D Overlay & Toasts | `register_hud` (`vise_draw_api_v1`) | `drawRect`, `drawText`, `createTexture`, `drawImage`, `showNotification` | Synthetic `UI_DRAW_RECT`, `UI_DRAW_TEXT`, `UI_DISABLE_MENU_CONTROLS`, `notify`, `texture_load`, `draw_image` |
| Game HUD & Spawning | `VISE::_SHOW_OBJECTIVE`, `VISE::_CLEAR_OBJECTIVE`, `VISE::_SHOW_HINT`, `VISE::_CREATE_PED`, `VISE::_CREATE_VEHICLE`, `VISE::_ADD_CASH` | `spawnPed`, `spawnVehicle`, `spawnObject`, `giveWeapon`, `addStoryCash` | `hud_subtitle_show`, `hud_subtitle_clear`, `hud_help_show`, `hud_help_clear`, `ped_create` |
| Target Image & Memory | `target_image`, `PatternScanner`, `invoke_guarded` | `getGameVersion`, `getHookVersion`, `getGameBase`, `logLine` | `game_name`, `game_build`, `game_image`, `game_find`, `game_call`, `log` |

---

## Supported Exports & ABI Coverage

### 1. ViceHook (`ViceHook.dll` + `ViceHook.lib`)

The Windows x64 bridge reports `0x002200` and exports 310 of the 351 ViceHook 0.34.0 SDK functions plus five VISE host bindings. See the [full list of missing functions](../compat/vicehook/README.md#missing-sdk-functions-through-0340) before relying on a newer import.

| Exports | First documented release | Behavior in VISE |
| :--- | :--- | :--- |
| `scriptRegister`, `scriptUnregister`, `scriptWait` | 0.6.0 or earlier | Loader-lock-safe registration and cooperative fibers on the script tick. Waits longer than 60 seconds are split into smaller waits. |
| `scriptRegisterAdditionalThread` | VISE alias | Registers another fiber for the module. |
| `nativeInit`, `nativePush64`, `nativeCall`, `nativeExists` | 0.6.0 or earlier | VISE native registry and dispatch, with 64-bit staging cells and support for 16-byte entities and vectors. |
| `keyboardHandlerRegister`, `keyboardHandlerUnregister`, `blockGameInput`, `getPadState` | 0.6.0 or earlier | Win32 transitions are delivered on the live script tick. Frame flags are tracked independently. Controller state merges XInput and already-open SDL 3 gamepads. The VISE XInput proxy suppresses the navigation buttons for the current frame. |
| `drawRect`, `drawText`, `createTexture`, `drawImage`, `showNotification` | 0.6.0 or earlier | Normalized coordinates, RGBA colors, textures and up to five notifications via VISE HUD. Notifications created while the live game is in the background wait for focus. |
| `spawnObject`, `spawnVehicle`, `spawnPed`, `giveWeapon`, `addStoryCash` | 0.6.0 or earlier | VISE creation and cash services and mapped game natives. Weapon and object fallback paths require the corresponding native bindings. |
| `flowRun` | 0.6.0 | Guarded 1.0.2.1 story-controller jumps and mission replay. See the command table below for supported syntax. |
| `getGameVersion`, `getHookVersion`, `logLine`, `getGameBase` | 0.6.0 or earlier | Reports the game PE timestamp, the bridge SDK version and the matched image base. Logs go to VISE. |
| `blockGameKey` | 0.7.0 | Suppresses an individual Win32 key in VISE's window input path until the next tick. |
| `getNativeCount`, `getLayerName`, `getLogPath`, `getPatterns` | 0.7.0 | Reports the VISE native registry count, host process, `vise.log` path and engine-pattern diagnostics. Availability is reported for patterns VISE has verified. |
| `getVehicleParts`, `addVehiclePart`, `removeVehiclePart` | 0.9.0 | Enumerates installed 1.0.2.1 vehicle parts. Changes use the vehicle natives, so parts those natives refuse remain unsupported. |
| `pluginsReload`, `getPluginCount`, `getPluginInfo` | 0.9.0 | Lists VISE loader attempts with Windows load status. Reload requests are coalesced and handled by the VISE worker after dispatch. The VISE-managed ViceHook plugins are reloaded. |
| `holdGameSaves`, `dropHeldSaves`, `autosaveRunning` | 0.9.1 | When the 1.0.2.1 script dispatch and save natives bind, holds story operations 0 and 1 and free-roam autosaves. The hold expires automatically. Released requests retry for up to 10 seconds. Manual pause saves and plugin native calls use their usual paths. |
| `getGameBuildName`, `gameStoryKnown`, `getHookBuild` | 0.9.1 | Reports the recognized 1.0.2.1 build and the VISE bridge build identifier. Text getters return the full byte length and NUL-terminate the part that fits. |
| `getHookKey`, `setHookKey`, `requestPluginReload`, `setPerfLog`, `gameInView` | 0.9.1 | Reads and persists reserved console and reload keys in `ViceHook.ini`, requests reload, logs bridge tick timings and checks foreground process ownership. The reserved keys toggle VISE Console and request a VISE-managed reload. |
| `keyToText`, `getTextWidth` | 0.10.0 | Translates a Win32 virtual-key press to UTF-8 in the calling thread's keyboard layout without reading Caps Lock or mutating dead-key state; measures font 0 (`drawText`) width in normalized viewport units via DirectWrite (including trailing spaces and the 6 px floor). |
| `unloadHandlerRegister` | 0.10.0 | Registers per-module unload callbacks invoked once in registration order on the game's script thread before script teardown on reload/unload (fault-isolated and reentrancy-safe; natives are allowed while running on the script thread, stalled reloads cancel before teardown can escape the script frame, `scriptWait` returns immediately, and spawning exports return `FALSE` inside handlers). |
| `nativeWatch` | 0.10.0 | Validates and registers up to four deduplicated watchers per known native (rejecting `PLAYER_PED_ID`, unknown hashes, and off-fiber calls) with automatic cleanup on plugin unload and optional host hook delegation. |
| `phoneAppAdd`, `phoneAppRemove`, `phoneAppShown` | 0.10.0 | Delegates up to six custom phone home-screen tiles to VISE's `vise_gameui_api_v1` phone app bridge, tracking per-open display counts via `phone_screen_state` / `phone_home_apps` and cleaning up tiles on unload. |
| `mapMarkerAdd`, `mapMarkerAddForEntity`, `mapMarkerMove`, `mapMarkerRemove`, `mapMarkerName` | 0.10.0 | Delegates coordinate and entity-following blips to `MAP::BLIP_ADD_FOR_COORDS`, `MAP::SET_BLIP_COORDS`, `MAP::REMOVE_BLIP`, `MAP::_BLIP_SET_TEXT_BY_HASH`, `ENTITY::DOES_ENTITY_EXIST`, and `ENTITY::GET_ENTITY_COORDS`, updating followed entities each tick and removing markers on unload. |
| `getFlowState`, `setFlowRunning`, `getFlowActiveNodes` | 0.10.0 | Delegates build 1.0.2.1 story-flow queries to `VISE::_FLOW_IS_RUNNING`, `VISE::_FLOW_ACTIVE_COUNT`, `VISE::_FLOW_ACTIVE_NODE`, `VISE::_FLOW_STATUS`, and `VISE::_IS_MISSION_ACTIVE`; `setFlowRunning` enforces ViceHook's busy/ticking guards and returns `TRUE` on no-op matches. |
| `drawTextFont`, `drawPoly`, `drawLine`, `beginMask`, `endMask` | ViceHook `larp-support` branch | Text in one of six Windows fonts, filled polygons, lines and an opacity grid over what follows. See [Overlay rendering](#overlay-rendering). |
| `drawImageAdd`, `preloadTextures`, `releaseTexture` | Leonida Undead's ViceHook | Additive tinted images (low byte of the tint is the strength, 128 = as is), ahead-of-time texture decoding and freeing. |
| `vise_compat_vicehook_init`, `vise_compat_vicehook_shutdown`, `vise_compat_vicehook_set_native_exists`, `vise_compat_vicehook_get_stats`, `vise_compat_vicehook_configure` | VISE host ABI | Binds VISE services and exposes diagnostics and loader controls. |

#### Overlay rendering

ViceHook paints its overlay on the CPU with Direct2D and DirectWrite (software target, 96 dpi, grayscale text antialiasing) and shows the picture over the game. When the DX12 overlay is up, VISE's bridge does the same: after each script tick a worker thread paints the frame's draw list that way (`compat/vicehook/src/vicehook_raster.cpp`) and hands the picture to the core, which shows it as one full-viewport texture (`layer_update` and `layer_draw` in `vise_vh_compat_services_v1`). Plugins keep ViceHook's look: its fonts (`drawText` is Segoe UI semibold; `drawTextFont` adds Impact, three Bahnschrift styles and Georgia), text sizes, bilinear image scaling, additive light and notifications, which ViceHook stacks at the bottom left. The picture is repainted only when the draw list or the viewport size changes.

Without those services (older hosts, offline tests), or if the core refuses a picture (larger than 8192 pixels on a side), the bridge draws through `vise_draw_api_v1` as before: `drawTextFont` falls back to the default font, `drawImageAdd` to a tinted image, `drawLine` to a line, and polygons and masks are skipped.

An optional `ViceHookOnLoad` export in a ViceHook plugin runs once per VISE-managed load, outside the Windows loader lock. The VISE loader worker runs it on initial loads and reloads. Native calls are refused inside the callback. Use a registered script fiber for game natives.

#### Story flow and mission replay through `flowRun`

Call `flowRun(line, out, cap)` from a ViceHook script fiber on Xbox Series 1.0.2.1. It returns `1` for a successful query or an accepted request and `0` for an error. When `out` and `cap` permit, it writes a NUL-terminated diagnostic. The same loader runs against offline native and engine-service fixtures.

| Input | Result |
| :--- | :--- |
| Empty string, `status`, or `ctl` | Reports the story-controller status, the live mission flag, and replay progress. |
| `active [COUNT]` | Lists active VISE mission replay script hashes and thread IDs, capped by `COUNT`. |
| `jump NODE` | Queues a single hexadecimal story node through `VISE::_FLOW_RUN`. The VISE story controller checks free roam, cooldown and VM readiness before running the request. Query `status` for the outcome. |
| `launch SCRIPT [STAGE_HASH]` | Streams the named mission or `0x`-prefixed script hash. It verifies free roam, checks the program's entry arguments, starts the thread, sets the program GUID, and unpauses it. The stage defaults to the catalog entry. Query `status` for the outcome of an asynchronous launch. |

Mission replay refuses known-crashing scripts, concurrent missions and entries that require a managed launch descriptor. The VISE story controller accepts one jump target with its default settings. The remaining runner commands `node`, `guid`, `finished`, `post`, `pass`, `arm`, `start` and `stop` return a diagnostic. Replay script hashes are distinct from story graph node IDs.

### 2. ScriptHook-VI (`shvi_api` ABI 1.0 - 1.14)

Every ScriptHook-VI plugin exporting `shvi_plugin_load` (and optional `shvi_plugin_unload`) receives a full ABI `1.14` `shvi_api` table:

| ABI Version | Functions | Status |
| :--- | :--- | :--- |
| 1.0 | `log`, `game_name`, `game_build`, `is_blocked`, `script_register`, `module_unregister`, `script_wait`, `native_init`, `native_push64`, `native_call`, `keyboard_register` | Full (`global_ptr` returns `NULL` as GTA VI has no global array) |
| 1.1 | `tick_register` | Full |
| 1.2 | `world_get_all`, `entity_ptr` | Returns `SHVI_E_UNSUPPORTED` / `NULL` (direct pool iteration unavailable via public ABI) |
| 1.3 | `static_ptr` | Returns `NULL` |
| 1.4 | `present_register`, `present_unregister` | Full registration/validation/fault-guarded dispatch |
| 1.5 | `native_exists` | Full (raw 64-bit hashes, bare/full JOAAT `0x5649...` engine hashes, synthetic UI natives, `STRING_HASH`) |
| 1.6 - 1.7 | `script_function_call`, `script_object_pin`, `script_object_unpin` | Returns `SHVI_E_UNSUPPORTED` |
| 1.8 | `hud_subtitle_show`, `hud_subtitle_clear`, `hud_help_show`, `hud_help_clear` | Full (bridged to `VISE::_SHOW_OBJECTIVE` / `_CLEAR_OBJECTIVE` / `_SHOW_HINT` / `_CLEAR_MESSAGE_REQUEST`) |
| 1.9 | `script_context_enter`, `script_context_leave`, `script_native_task`, `script_task_is_completed` | Returns `SHVI_E_UNSUPPORTED` |
| 1.10 | `script_owner_tick` | Full (`SHVI_OK` inside script/tick callback, `SHVI_E_NOT_READY` outside) |
| 1.11 | `input_block`, `notify`, `texture_load`, `draw_image` | Full (backed by VISE HUD overlay) |
| 1.12 | `ped_create` | Full (bridged to `VISE::_CREATE_PED`) |
| 1.13 | `game_image` | Full (backed by VISE `target_image`) |
| 1.14 | `game_find`, `game_call` | Full (`PatternScanner` + `invoke_guarded` for 0..12 args; `game_hook`/`game_unhook` return `SHVI_E_UNSUPPORTED` by design) |

---

## Recompiling Mods Directly with `sdk/compat/`

Mod authors can include VISE's MIT compatibility SDK headers directly via CMake (`vise::compat_sdk`) or by adding `sdk/compat/` to their include path:

- **ViceHook source compatibility:** `#include <vicehook/main.h>`, `#include <vicehook/nativecaller.h>`, `#include <vicehook/types.h>` (link against `ViceHook.lib` from target `vise_compat_vicehook`).
- **ScriptHook-VI source compatibility:** `#include <shvi/shvi.h>` (C11) or `#include <shvi/shvi.hpp>` (C++20).
- **Migrating to native VISE ABI 1.6:** `#include <vise_compat.hpp>` provides `EntityRef`, `Vec3Cell`, `engine_hash()`, `wait_ms()`, and `invoke_hash<R>()` directly on top of `<vise.hpp>` with zero external DLL dependencies.
