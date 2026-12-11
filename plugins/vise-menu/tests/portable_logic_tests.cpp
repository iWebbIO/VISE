#include "carry_spawner_logic.hpp"
#include "explosion_catalog.hpp"
#include "first_person_controller.hpp"
#include "input_nav.hpp"
#include "leonida_landmarks.hpp"
#include "loadout_presets.hpp"
#include "luau_script_manager.hpp"
#include "menu_settings.hpp"
#include "object_ped_catalog.hpp"
#include "ped_catalog_data.hpp"
#include "plugin_menu_registry.hpp"
#include "saved_locations.hpp"
#include "scenario_catalog.hpp"
#include "scarlett_runtime.hpp"
#include "vehicle_catalog.hpp"
#include "vehicle_favorites.hpp"
#include "wardrobe_catalog_data.hpp"
#include "wardrobe_logic.hpp"
#include "world_poi_catalog.hpp"

#include <algorithm>
#include <atomic>
#include <cmath>
#include <cstddef>
#include <cstdint>
#include <cstdio>
#include <cstdlib>
#include <filesystem>
#include <fstream>
#include <limits>
#include <string>
#include <string_view>
#include <thread>
#include <unordered_set>
#include <vector>

namespace {

int g_failures = 0;

void check(bool cond, const char* expr, int line) {
    if (!cond) {
        std::fprintf(stderr, "[FAIL] portable_logic_tests.cpp:%d: %s\n", line, expr);
        ++g_failures;
    }
}

#define CHECK(expr) check(static_cast<bool>(expr), #expr, __LINE__)

struct ScopedTempDir {
    std::filesystem::path path;
    explicit ScopedTempDir(std::string_view suffix) {
        std::error_code ec;
        path = std::filesystem::temp_directory_path(ec) / ("vise_menu_portable_" + std::string(suffix));
        std::filesystem::remove_all(path, ec);
        std::filesystem::create_directories(path, ec);
    }
    ~ScopedTempDir() {
        std::error_code ec;
        std::filesystem::remove_all(path, ec);
    }
};

void test_input_nav() {
    using namespace vise_menu;

    CHECK(std::string_view(gamepad_combo_label(static_cast<int>(GamepadCombo::RbDpadLeft))) == "RB + D-Pad Left");
    CHECK(std::string_view(gamepad_combo_short_hint(static_cast<int>(GamepadCombo::RbA))) == "RB+A");

    GamepadNavPoller poller;
    const auto chord = static_cast<std::uint16_t>(kXInputRightShoulder | kXInputDpadLeft);
    const auto a1 = poller.poll(chord, /*menu_open=*/false, /*gamepad_enabled=*/true,
                                static_cast<int>(GamepadCombo::RbDpadLeft), 100);
    CHECK(a1.toggle && !a1.left);

    // Holding chord does not re-trigger or leak D-Pad Left until released.
    const auto a2 = poller.poll(chord, /*menu_open=*/true, /*gamepad_enabled=*/true,
                                static_cast<int>(GamepadCombo::RbDpadLeft), 600);
    CHECK(!a2.any());

    // Release, then test initial press + key repeat on D-Pad Down.
    CHECK(!poller.poll(0u, true, true, 0, 650).any());
    CHECK(poller.poll(kXInputDpadDown, true, true, 0, 700).down);
    CHECK(!poller.poll(kXInputDpadDown, true, true, 0, 900).down);
    CHECK(poller.poll(kXInputDpadDown, true, true, 0, 1050).down);

    // Menu closed suppresses navigation inputs.
    CHECK(!poller.poll(kXInputDpadUp, false, true, 0, 1200).any());
    CHECK(should_suppress_game_vk(0x26u, /*menu_open=*/true, /*filter_active=*/false));
    CHECK(!should_suppress_game_vk(0x26u, /*menu_open=*/false, /*filter_active=*/false));
}

void test_cash_adjustments() {
    using namespace vise_menu::scarlett;
    const auto near_cap = plan_cash_adjustment(CashBucket::Wallet, 999'500, 1000, false);
    CHECK(near_cap.target == kSafeWalletBalance && near_cap.native_delta == 500 && near_cap.limited);
    const auto at_cap = plan_cash_adjustment(CashBucket::Wallet, kSafeWalletBalance, INT64_MAX, false);
    CHECK(at_cap.target == kSafeWalletBalance && at_cap.native_delta == 0 && at_cap.limited);
    const auto below_zero = plan_cash_adjustment(CashBucket::Wallet, 500, INT64_MIN, false);
    CHECK(below_zero.target == 0 && below_zero.native_delta == -500 && below_zero.limited);
    const auto over_cap = plan_cash_adjustment(CashBucket::Wallet, 10'000'000, -1000, false);
    CHECK(over_cap.target == 999'000 && over_cap.native_delta == -9'001'000 && over_cap.limited);
    const auto safe_set = plan_cash_adjustment(CashBucket::Wallet, INT64_MAX, 10'000, true);
    CHECK(safe_set.target == 10'000 && safe_set.native_delta == 10'000 - kMaxCashBalance);
    const auto set_up = plan_cash_adjustment(CashBucket::Wallet, 1'000, 100'000, true);
    CHECK(set_up.native_delta == 99'000 && !set_up.limited);
    const auto bank = plan_cash_adjustment(CashBucket::Bank, 2'000'000, 1000, false);
    CHECK(bank.target == 2'001'000 && bank.native_delta == 1000 && !bank.limited);
}

void test_fast_run_reset_settings() {
    using namespace vise_menu;
    CHECK(fast_run_needs_reset(1.0f, true, false));
    CHECK(fast_run_needs_reset(1.0f, false, true));
    CHECK(!fast_run_needs_reset(1.0f, false, false));
    CHECK(!fast_run_needs_reset(3.0f, true, false));
    CHECK(sanitize_fast_run_multiplier(1.005f) == 1.0f);
    CHECK(sanitize_fast_run_multiplier(3.5f) == 3.0f);
    CHECK(sanitize_fast_run_multiplier(std::numeric_limits<float>::quiet_NaN()) == 1.0f);

    ScopedTempDir tmp("fast_run");
    const auto path = tmp.path / "vise-menu-settings.json";
    MenuSettingsStore store(path);
    MenuProfileData profile{};
    profile.prefs.fast_run_mult = 3.0f;
    store.set_data(profile);
    CHECK(store.save());
    profile.prefs.fast_run_mult = 1.005f;
    profile.prefs.infinite_focus = true;
    store.set_data(profile);
    CHECK(store.save());
    MenuSettingsStore reloaded(path);
    CHECK(reloaded.load());
    CHECK(reloaded.data().prefs.fast_run_mult == 1.0f);
    CHECK(reloaded.data().prefs.infinite_focus);
    CHECK(!MenuProfileData{}.prefs.infinite_focus);
}

void test_menu_settings() {
    using namespace vise_menu;

    CHECK(is_valid_quick_hotkey_vk(0));
    CHECK(sanitize_quick_hotkey_vk(0xDEAD) == 0);
    CHECK(std::string_view(quick_hotkey_vk_label(0)) == "Off");

    MenuSettings raw_ui{};
    raw_ui.theme = 99;
    raw_ui.ui_scale = 5.0f;
    raw_ui.menu_opacity = -1.0f;
    raw_ui.toggle_vk = 0x1234;
    const MenuSettings clean_ui = sanitize_menu_settings(raw_ui);
    CHECK(clean_ui.theme == static_cast<int>(ThemeId::Count) - 1);
    CHECK(clean_ui.ui_scale <= 1.50f && clean_ui.menu_opacity >= 0.80f);
    CHECK(clean_ui.toggle_vk == 0x73);

    ScopedTempDir tmp("settings");
    MenuSettingsStore store(tmp.path / "vise-menu-settings.json");
    MenuProfileData prof{};
    prof.ui.theme = static_cast<int>(ThemeId::ViceDusk);
    prof.prefs.speedometer_enabled = true;
    prof.prefs.speed_use_mph = true;
    prof.prefs.godmode = true;
    prof.bookmarks.push_back(CustomBookmark{"Vice Beach", 120.5f, -400.25f, 12.0f, 1.5f});
    store.set_data(prof);
    CHECK(store.save());

    MenuProfileData parsed{};
    CHECK(MenuSettingsStore::parse_json(store.serialize_json(), parsed));
    CHECK(parsed.ui.theme == static_cast<int>(ThemeId::ViceDusk));
    CHECK(parsed.prefs.speedometer_enabled && parsed.prefs.speed_use_mph && parsed.prefs.godmode);
    CHECK(parsed.bookmarks.size() == 1u && parsed.bookmarks[0].name == "Vice Beach");

    MenuSettingsStore reloaded(tmp.path / "vise-menu-settings.json");
    CHECK(reloaded.load());
    CHECK(reloaded.data().ui.theme == static_cast<int>(ThemeId::ViceDusk));
    CHECK(reloaded.data().bookmarks.size() == 1u);
}

void test_vehicle_favorites() {
    using namespace vise_menu;

    VehicleFavoritesStore store;
    CHECK(store.toggle_favorite("  Banshee  "));
    CHECK(store.is_favorite("banshee"));
    CHECK(store.top_favorite().has_value() && *store.top_favorite() == "banshee");

    store.record_recent_spawn("Banshee", "Bravado Banshee");
    store.record_recent_spawn("Sultan", "Karin Sultan");
    CHECK(store.recent_spawns().size() == 2u);
    CHECK(store.recent_spawns()[0].model == "sultan");

    VehiclePreset p{};
    p.name = "Drift Spec";
    p.model = "Banshee";
    p.top_speed_mult = 99.0f; // clamped by sanitize_vehicle_preset
    store.add_preset(p);
    CHECK(store.presets().size() == 1u);
    CHECK(store.presets()[0].top_speed_mult <= 5.0f);

    const std::string json = store.serialize_json();
    VehicleFavoritesStore loaded;
    CHECK(loaded.parse_json(json));
    CHECK(loaded.is_favorite("banshee"));
    CHECK(loaded.presets().size() == 1u && loaded.presets()[0].name == "Drift Spec");
    CHECK(loaded.recent_spawns().size() == 2u);
}

void test_luau_script_manager() {
    using namespace vise_menu;

    CHECK(is_valid_luau_filename("demo_script.luau"));
    CHECK(!is_valid_luau_filename("../escape.luau"));
    CHECK(!is_valid_luau_filename("CON.luau"));
    CHECK(!is_valid_luau_filename("notes.txt"));
    CHECK(format_luau_display_name("my_cool_mod.luau") == "My Cool Mod");
    CHECK(!format_script_size(1536u).empty());

    ScopedTempDir tmp("luau");
    LuauScriptManager mgr(tmp.path);
    const auto created = mgr.create_starter_script();
    CHECK(created.ok);

    auto snap = mgr.scan();
    CHECK(snap.scripts_dir_exists && !snap.scripts_dir_rejected);
    CHECK(snap.active_count == 1u && snap.scripts.size() == 1u);

    const std::string fname = snap.scripts[0].filename;
    CHECK(mgr.disable_script(fname).ok);
    snap = mgr.scan();
    CHECK(snap.active_count == 0u && snap.disabled_count == 1u);

    CHECK(mgr.enable_script(fname).ok);
    snap = mgr.scan();
    CHECK(snap.active_count == 1u && snap.disabled_count == 0u);
}

void test_leonida_landmarks() {
    using namespace vise_menu;

    CHECK(kTeleportPresets.size() == 27u);
    CHECK(!is_within_leonida_bounds(kLeonidaMaxX + 10.0f, 0.0f));
    CHECK(std::string_view(classify_leonida_region(kLeonidaMaxX + 10.0f, 0.0f)) == "Out of Bounds");

    for (const auto& preset : kTeleportPresets) {
        CHECK(preset.name != nullptr && std::string_view(preset.name).size() > 0u);
        CHECK(std::isfinite(preset.x) && std::isfinite(preset.y) && std::isfinite(preset.fallback_z));
        CHECK(is_within_leonida_bounds(preset.x, preset.y));
        CHECK(std::string_view(classify_leonida_region(preset.x, preset.y)) != "Out of Bounds");
    }
}

void test_vehicle_catalog() {
    using namespace vise_menu;

    CHECK(kVehicleCategories.size() == 25u);
    CHECK(kVehicleCatalog.size() == 329u);
    CHECK(find_vehicle_category(kVehicleCategories[0].id) != nullptr);
    CHECK(find_vehicle_category("nonexistent_category") == nullptr);

    std::unordered_set<std::string_view> models;
    for (const auto& v : kVehicleCatalog) {
        CHECK(v.model != nullptr && v.display != nullptr);
        CHECK(find_vehicle_category(v.category) != nullptr);
        CHECK(models.insert(v.model).second);
    }
    const auto* first = find_catalog_vehicle_by_model(kVehicleCatalog[0].model);
    CHECK(first != nullptr && std::string_view(first->model) == kVehicleCatalog[0].model);
    CHECK(find_catalog_vehicle_by_hash(natives::model_hash64(kVehicleCatalog[0].model)) == first);
}

void test_explosion_catalog() {
    using namespace vise_menu;

    CHECK(kVerifiedExplosionTags.size() == 59u);
    const auto* rocket = find_explosion_tag(kExplosionTagDefault);
    CHECK(rocket != nullptr && std::string_view(rocket->enum_name) == "EXP_TAG_ROCKET");
    CHECK(find_explosion_tag_by_name("EXP_TAG_ROCKET") == rocket);
    CHECK(find_explosion_tag(999) == nullptr);
    CHECK(format_explosion_tag_label(kExplosionTagDefault) == "38: Rocket");
    CHECK(format_explosion_tag_label(999) == "999: Uncracked Tag");

    std::unordered_set<int32_t> ids;
    for (const auto& e : kVerifiedExplosionTags) {
        CHECK(e.id >= kExplosionTagMin && e.id <= kExplosionTagMax);
        CHECK(ids.insert(e.id).second);
    }
}

void test_clock_pause_route() {
    using namespace vise_menu::scarlett;

    // Offline / mock / non-1.0.2.1 host always invokes CLOCK::PAUSE_CLOCK native.
    CHECK(select_clock_pause_route(false, false, false) == ClockPauseRoute::Native);
    CHECK(select_clock_pause_route(false, true, false) == ClockPauseRoute::Native);

    // Mapped 1.0.2.1 image with verified script handler probe & non-null handler uses native safely.
    CHECK(select_clock_pause_route(true, true, true) == ClockPauseRoute::Native);

    // Mapped 1.0.2.1 image with null script handler (non-script thread or containerless script)
    // MUST bypass CLOCK::PAUSE_CLOCK (which dereferences [handler + 0x123] at +0x29974E8 without
    // a null check while holding mutex 0x14AAD44E0) and write g_clockPaused directly.
    CHECK(select_clock_pause_route(true, true, false) == ClockPauseRoute::DirectGlobalFlag);

    // Mapped 1.0.2.1 image where handler probe prologue check failed must also take the safe fallback.
    CHECK(select_clock_pause_route(true, false, false) == ClockPauseRoute::DirectGlobalFlag);
    CHECK(select_clock_pause_route(true, false, true) == ClockPauseRoute::DirectGlobalFlag);
}

void test_ped_lock_key_packing() {
    using namespace vise_menu::scarlett;

    // 1.0.2.1 0x141171280 packs tid into low 32 bits and source_hash (0x48391B87) into high 32 bits.
    CHECK(kPedScriptLockSourceHash == 0x48391B87u);
    CHECK(static_cast<int32_t>(PedLockKind::Freeze) == 0);
    CHECK(static_cast<int32_t>(PedLockKind::Collision) == 2);
    CHECK(pack_ped_lock_key(0u) == 0x48391B8700000000ull);
    CHECK(pack_ped_lock_key(0x12345678u) == 0x48391B8712345678ull);
    CHECK(pack_ped_lock_key(0xFFFFFFFFu, 0x01020304u) == 0x01020304FFFFFFFFull);
}

struct FakeCameraComponent {
    std::uint64_t vtable = 0u;
    std::uint8_t pad0[0x90]{};
    std::int32_t mode = 0;      // +0x98
    std::uint8_t pad1[0x0C]{};
    std::int32_t req = -1;      // +0xA8
};
static_assert(offsetof(FakeCameraComponent, mode) == vise_menu::scarlett::kFpModeOff);
static_assert(offsetof(FakeCameraComponent, req) == vise_menu::scarlett::kFpRequestOff);

struct FakeFpHarness {
    static constexpr std::uintptr_t kFakeBase = 0x140000000ull;

    bool verify_ok = true;
    bool arm_ok = true;
    bool fail_reads = false;
    bool fail_writes = false;
    std::uintptr_t captured_slot = 0u;

    int verify_calls = 0;
    int arm_calls = 0;
    int disarm_calls = 0;
    int read_i32_calls = 0;
    int write_i32_calls = 0;

    vise_menu::scarlett::FirstPersonControllerOps ops() noexcept {
        vise_menu::scarlett::FirstPersonControllerOps o{};
        o.ctx = this;
        o.verify_binary = [](void* ctx, std::uintptr_t* out_base, const char** out_why) noexcept -> bool {
            auto& h = *static_cast<FakeFpHarness*>(ctx);
            ++h.verify_calls;
            if (!h.verify_ok) {
                *out_why = "mock signature mismatch";
                return false;
            }
            *out_base = kFakeBase;
            *out_why = "";
            return true;
        };
        o.arm_hook = [](void* ctx, const char** out_why) noexcept -> bool {
            auto& h = *static_cast<FakeFpHarness*>(ctx);
            ++h.arm_calls;
            if (!h.arm_ok) {
                *out_why = "mock arm failed";
                return false;
            }
            return true;
        };
        o.disarm_hook = [](void* ctx) noexcept -> bool {
            auto& h = *static_cast<FakeFpHarness*>(ctx);
            ++h.disarm_calls;
            return true;
        };
        o.read_captured_component = [](void* ctx) noexcept -> std::uintptr_t {
            return static_cast<const FakeFpHarness*>(ctx)->captured_slot;
        };
        o.read_u64 = [](void* ctx, std::uintptr_t addr, std::uint64_t& out) noexcept -> bool {
            const auto& h = *static_cast<const FakeFpHarness*>(ctx);
            if (h.fail_reads || addr == 0u) {
                return false;
            }
            out = *reinterpret_cast<const std::uint64_t*>(addr);
            return true;
        };
        o.read_i32 = [](void* ctx, std::uintptr_t addr, std::int32_t& out) noexcept -> bool {
            auto& h = *static_cast<FakeFpHarness*>(ctx);
            ++h.read_i32_calls;
            if (h.fail_reads || addr == 0u) {
                return false;
            }
            out = *reinterpret_cast<const std::int32_t*>(addr);
            return true;
        };
        o.write_i32 = [](void* ctx, std::uintptr_t addr, std::int32_t val) noexcept -> bool {
            auto& h = *static_cast<FakeFpHarness*>(ctx);
            ++h.write_i32_calls;
            if (h.fail_writes || addr == 0u) {
                return false;
            }
            *reinterpret_cast<std::int32_t*>(addr) = val;
            return true;
        };
        return o;
    }
};

void test_first_person_controller() {
    using namespace vise_menu::scarlett;

    // 1. Normal acquire -> apply -> toggle off -> two-step restore (-1 via 0).
    {
        FakeFpHarness h{};
        const auto ops = h.ops();
        FakeCameraComponent comp{};
        comp.vtable = static_cast<std::uint64_t>(FakeFpHarness::kFakeBase + kFpVtableRva);
        comp.mode = kFpModeThird;
        comp.req = kFpReqNone;

        FirstPersonController ctrl{};
        CHECK(ctrl.supported(ops));
        CHECK(h.verify_calls == 1);
        CHECK(std::string_view(ctrl.status(true, false, false, ops)) == "Binding Camera...");

        // First active tick arms the hook.
        ctrl.tick(true, false, 1.0, ops);
        CHECK(ctrl.patched && h.arm_calls == 1 && ctrl.component == 0u);

        // Game thread captures the component; next tick disarms, adopts, and writes +0xA8 = 2.
        h.captured_slot = reinterpret_cast<std::uintptr_t>(&comp);
        ctrl.tick(true, false, 1.1, ops);
        CHECK(!ctrl.patched && h.disarm_calls == 1);
        CHECK(ctrl.component == reinterpret_cast<std::uintptr_t>(&comp));
        CHECK(ctrl.applied && ctrl.saved_req == kFpReqNone);
        CHECK(comp.req == kFpModeFirst);
        CHECK(std::string_view(ctrl.status(true, false, false, ops)) == "Switching...");

        comp.mode = kFpModeFirst;
        CHECK(std::string_view(ctrl.status(true, false, false, ops)) == "Active (1.0.2.1)");

        // Toggle off: put_back writes 0 (third person) and enters restoring state.
        ctrl.tick(false, false, 2.0, ops);
        CHECK(!ctrl.applied && ctrl.restoring);
        CHECK(comp.req == kFpModeThird);

        // Before engine leaves mode 2 and before 2.0s timeout, stay restoring at 0.
        ctrl.tick(false, false, 3.0, ops);
        CHECK(ctrl.restoring && comp.req == kFpModeThird);

        // Once engine transitions to third person, finish_restore restores saved_req (-1).
        comp.mode = kFpModeThird;
        ctrl.tick(false, false, 3.1, ops);
        CHECK(!ctrl.restoring && comp.req == kFpReqNone);
    }

    // 2. put_back() and finish_restore() reject recycled/mismatched vtables without writing +0xA8.
    {
        FakeFpHarness h{};
        const auto ops = h.ops();
        FakeCameraComponent comp{};
        comp.vtable = static_cast<std::uint64_t>(FakeFpHarness::kFakeBase + kFpVtableRva);
        comp.mode = kFpModeFirst;
        comp.req = kFpReqNone;

        FirstPersonController ctrl{};
        ctrl.tick(true, false, 1.0, ops);
        h.captured_slot = reinterpret_cast<std::uintptr_t>(&comp);
        ctrl.tick(true, false, 1.1, ops);
        CHECK(ctrl.applied && comp.req == kFpModeFirst);

        // Simulate UAF/object recycling: vtable no longer matches camera component.
        comp.vtable = 0xDEADBEEFCAFEBABEull;
        comp.req = kFpModeFirst;
        const int writes_before = h.write_i32_calls;
        const int reads_before = h.read_i32_calls;

        // mode() must refuse to read +0x98 from recycled object.
        CHECK(ctrl.mode(ops) == -1);
        CHECK(h.read_i32_calls == reads_before);

        // put_back() must not read or write +0xA8 and must reset stale state safely.
        ctrl.put_back(2.0, ops);
        CHECK(h.write_i32_calls == writes_before);
        CHECK(h.read_i32_calls == reads_before);
        CHECK(comp.req == kFpModeFirst);
        CHECK(ctrl.component == 0u && !ctrl.applied && !ctrl.restoring && !ctrl.faulted);
    }

    // 3. shutdown() disarms, restores saved_req == -1 (never stuck at 0), and resets state cleanly.
    {
        FakeFpHarness h{};
        const auto ops = h.ops();
        FakeCameraComponent comp{};
        comp.vtable = static_cast<std::uint64_t>(FakeFpHarness::kFakeBase + kFpVtableRva);
        comp.mode = kFpModeFirst;
        comp.req = kFpReqNone;

        FirstPersonController ctrl{};
        ctrl.tick(true, false, 1.0, ops);
        h.captured_slot = reinterpret_cast<std::uintptr_t>(&comp);
        ctrl.tick(true, false, 1.1, ops);
        CHECK(ctrl.applied && comp.req == kFpModeFirst && ctrl.saved_req == kFpReqNone);

        // Trigger periodic verify window so hook is also armed when shutdown() runs.
        h.captured_slot = 0u;
        ctrl.tick(true, false, 5.0, ops);
        CHECK(ctrl.patched);

        const int disarms_before = h.disarm_calls;
        ctrl.shutdown(ops);
        CHECK(!ctrl.patched && h.disarm_calls == disarms_before + 1);
        CHECK(comp.req == kFpReqNone); // restored directly to -1, not stuck at 0
        CHECK(ctrl.component == 0u && !ctrl.applied && !ctrl.restoring);
        CHECK(ctrl.next_verify == 0.0 && ctrl.restore_by == 0.0 && ctrl.saved_req == kFpReqNone);

        // Clean hot-reload: next active tick re-arms and re-acquires component.
        const int arms_before_reload = h.arm_calls;
        ctrl.tick(true, false, 0.5, ops);
        CHECK(ctrl.patched && h.arm_calls == arms_before_reload + 1);
        h.captured_slot = reinterpret_cast<std::uintptr_t>(&comp);
        ctrl.tick(true, false, 0.6, ops);
        CHECK(!ctrl.patched && ctrl.applied && comp.req == kFpModeFirst);

        // Case B: shutdown() while mid-restore (restoring == true, +0xA8 == 0, saved_req == -1).
        ctrl.tick(false, false, 1.0, ops);
        CHECK(!ctrl.applied && ctrl.restoring && comp.req == kFpModeThird);
        ctrl.shutdown(ops);
        CHECK(comp.req == kFpReqNone);
        CHECK(ctrl.component == 0u && !ctrl.applied && !ctrl.restoring && ctrl.next_verify == 0.0);

        // Case C: shutdown() with recycled component still disarms without touching +0xA8.
        ctrl.tick(true, false, 2.0, ops);
        h.captured_slot = reinterpret_cast<std::uintptr_t>(&comp);
        ctrl.tick(true, false, 2.1, ops);
        h.captured_slot = 0u;
        ctrl.tick(true, false, 6.0, ops); // re-arm for periodic verify
        CHECK(ctrl.patched && ctrl.applied);
        comp.vtable = 0xBAD0000012345678ull;
        const int writes_before_recycled_sd = h.write_i32_calls;
        ctrl.shutdown(ops);
        CHECK(!ctrl.patched);
        CHECK(h.write_i32_calls == writes_before_recycled_sd);
        CHECK(ctrl.component == 0u && !ctrl.applied && !ctrl.restoring);
    }

    // 4. paused == true never triggers arm() even past next_verify, and finishes restore cleanly.
    {
        FakeFpHarness h{};
        const auto ops = h.ops();
        FakeCameraComponent comp{};
        comp.vtable = static_cast<std::uint64_t>(FakeFpHarness::kFakeBase + kFpVtableRva);
        comp.mode = kFpModeFirst;
        comp.req = kFpReqNone;

        FirstPersonController ctrl{};
        ctrl.tick(true, false, 1.0, ops);
        h.captured_slot = reinterpret_cast<std::uintptr_t>(&comp);
        ctrl.tick(true, false, 1.1, ops);
        CHECK(ctrl.applied && !ctrl.patched && h.arm_calls == 1);
        CHECK(ctrl.next_verify > 4.0);

        // Pause well past next_verify (t = 10.0, 20.0, 100.0): must NEVER call arm().
        ctrl.tick(true, true, 10.0, ops);
        CHECK(h.arm_calls == 1 && !ctrl.patched && !ctrl.applied && ctrl.restoring);
        CHECK(comp.req == kFpModeThird);

        ctrl.tick(true, true, 12.5, ops); // past 2.0s restore timeout
        CHECK(h.arm_calls == 1 && !ctrl.patched && !ctrl.restoring);
        CHECK(comp.req == kFpReqNone);

        ctrl.tick(true, true, 100.0, ops);
        CHECK(h.arm_calls == 1 && !ctrl.patched);

        // Also verify paused when component == 0u never calls arm().
        ctrl.shutdown(ops);
        ctrl.tick(true, true, 200.0, ops);
        CHECK(h.arm_calls == 1 && !ctrl.patched && ctrl.component == 0u);
    }

    // 5. Write fault disables controller for session and disarms cleanly.
    {
        FakeFpHarness h{};
        const auto ops = h.ops();
        FakeCameraComponent comp{};
        comp.vtable = static_cast<std::uint64_t>(FakeFpHarness::kFakeBase + kFpVtableRva);
        comp.mode = kFpModeThird;
        comp.req = kFpReqNone;

        FirstPersonController ctrl{};
        ctrl.tick(true, false, 1.0, ops);
        h.captured_slot = reinterpret_cast<std::uintptr_t>(&comp);
        h.fail_writes = true;
        ctrl.tick(true, false, 1.1, ops);
        CHECK(ctrl.faulted && !ctrl.applied && !ctrl.patched && ctrl.component == 0u);
        CHECK(!ctrl.supported(ops));
    }
}

void test_loadout_presets() {
    using namespace vise_menu;

    // Sanitization invariants
    {
        LoadoutPreset raw{};
        raw.name = "  \x01Night\x7F Run  ";
        raw.vehicle_model = "  BANSHEE  ";
        raw.plate_text = "  vice-6!@#12345  ";
        raw.fast_run_mult = 9.0f;
        raw.has_position = true;
        raw.pos_x = std::numeric_limits<float>::quiet_NaN();
        raw.pos_y = 10.0f;
        raw.pos_z = 20.0f;
        raw.heading_rad = std::numeric_limits<float>::infinity();

        const LoadoutPreset clean = sanitize_loadout_preset(raw);
        CHECK(clean.name == "Night Run");
        CHECK(clean.vehicle_model == "banshee");
        CHECK(clean.vehicle_display_name == "banshee");
        CHECK(clean.plate_text == "VICE6123");
        CHECK(clean.fast_run_mult == 3.0f);
        CHECK(!clean.has_position && clean.pos_x == 0.0f && clean.heading_rad == 0.0f);

        LoadoutPreset bad_heading{};
        bad_heading.name = "Beach";
        bad_heading.has_position = true;
        bad_heading.pos_x = 12.0f;
        bad_heading.pos_y = 34.0f;
        bad_heading.pos_z = 5.0f;
        bad_heading.heading_rad = std::numeric_limits<float>::quiet_NaN();
        bad_heading.fast_run_mult = std::numeric_limits<float>::quiet_NaN();
        const LoadoutPreset clean_h = sanitize_loadout_preset(bad_heading);
        CHECK(clean_h.has_position && clean_h.heading_rad == 0.0f && clean_h.fast_run_mult == 1.0f);
    }

    // UB regression: NaN, Infinity, >UINT32_MAX, and negative hash values must be rejected cleanly.
    {
        const std::string hostile_json = R"({
          "version": 1,
          "loadouts": [
            {
              "name": "BadNonFinite",
              "paint_primary_mod_hash": NaN,
              "paint_secondary_mod_hash": Infinity,
              "primary_weapon_hash": -1
            },
            {
              "name": "BadOutOfRange",
              "paint_primary_mod_hash": 4294967296,
              "paint_secondary_mod_hash": 1e20,
              "primary_weapon_hash": -42.5
            },
            {
              "name": "ValidBoundaries",
              "paint_primary_mod_hash": 4294967295,
              "paint_secondary_mod_hash": 0,
              "primary_weapon_hash": 3249783761
            }
          ]
        })";

        LoadoutPresetStore parsed;
        CHECK(parsed.parse_json(hostile_json));
        CHECK(parsed.size() == 3u);

        const auto p0 = parsed.find_by_name("BadNonFinite");
        CHECK(p0.has_value());
        CHECK(p0->paint_primary_mod_hash == 0u);
        CHECK(p0->paint_secondary_mod_hash == 0u);
        CHECK(p0->primary_weapon_hash == 0u);

        const auto p1 = parsed.find_by_name("BadOutOfRange");
        CHECK(p1.has_value());
        CHECK(p1->paint_primary_mod_hash == 0u);
        CHECK(p1->paint_secondary_mod_hash == 0u);
        CHECK(p1->primary_weapon_hash == 0u);

        const auto p2 = parsed.find_by_name("validboundaries");
        CHECK(p2.has_value());
        CHECK(p2->paint_primary_mod_hash == UINT32_MAX);
        CHECK(p2->paint_secondary_mod_hash == 0u);
        CHECK(p2->primary_weapon_hash == 3249783761u);

        CHECK(!parsed.parse_json(""));
        CHECK(!parsed.parse_json("{\"version\": 1}"));
        CHECK(!parsed.parse_json("{\"loadouts\": [}"));
    }

    // CRUD, case-insensitive upsert, capacity eviction, and atomic file round-trip.
    {
        LoadoutPresetStore store;
        LoadoutPreset p1{};
        p1.vehicle_model = "Banshee";
        p1.vehicle_display_name = "Bravado Banshee";
        p1.paint_primary_mod_hash = UINT32_MAX;
        p1.paint_secondary_mod_hash = 0x12345678u;
        p1.paint_preset_name = "Vice Neon";
        p1.plate_text = "leonida1";
        p1.vehicle_god_mode = true;
        p1.bulletproof_tyres = true;
        p1.infinite_nitrous = true;
        p1.god_mode = true;
        p1.never_wanted = true;
        p1.super_jump = true;
        p1.infinite_ammo = true;
        p1.no_reload = true;
        p1.fast_run_mult = 2.25f;
        p1.primary_weapon_hash = 0xAABBCCDDu;
        p1.has_position = true;
        p1.pos_x = 123.5f;
        p1.pos_y = -456.25f;
        p1.pos_z = 18.75f;
        p1.heading_rad = 1.25f;

        const LoadoutPreset auto_saved = store.upsert(p1);
        CHECK(auto_saved.name == "Bravado Banshee #1");
        CHECK(store.size() == 1u);

        // Case-insensitive update in place.
        LoadoutPreset updated = auto_saved;
        updated.name = "bravado banshee #1";
        updated.plate_text = "vise031";
        store.upsert(updated);
        CHECK(store.size() == 1u);
        CHECK(store.presets()[0].plate_text == "VISE031");

        ScopedTempDir tmp("loadouts");
        const auto file_path = tmp.path / "loadouts.json";
        CHECK(store.save_to_file(file_path));

        LoadoutPresetStore reloaded;
        CHECK(reloaded.load_from_file(file_path));
        CHECK(reloaded.size() == 1u);
        const auto& r = reloaded.presets()[0];
        CHECK(r.name == "bravado banshee #1");
        CHECK(r.vehicle_model == "banshee");
        CHECK(r.paint_primary_mod_hash == UINT32_MAX);
        CHECK(r.paint_secondary_mod_hash == 0x12345678u);
        CHECK(r.primary_weapon_hash == 0xAABBCCDDu);
        CHECK(r.plate_text == "VISE031");
        CHECK(r.vehicle_god_mode && r.bulletproof_tyres && r.infinite_nitrous);
        CHECK(r.god_mode && r.never_wanted && r.super_jump && r.infinite_ammo && r.no_reload);
        CHECK(std::fabs(r.fast_run_mult - 2.25f) < 0.02f);
        CHECK(r.has_position && std::fabs(r.pos_x - 123.5f) < 0.01f && std::fabs(r.pos_y - (-456.25f)) < 0.01f);

        // Path traversal rejected.
        CHECK(!reloaded.load_from_file(tmp.path / ".." / "loadouts.json"));

        // Removal & max-capacity eviction.
        std::string removed_name;
        CHECK(!reloaded.remove_by_index(5u, &removed_name));
        CHECK(reloaded.remove_by_index(0u, &removed_name) && removed_name == "bravado banshee #1");
        CHECK(reloaded.empty());

        for (std::size_t i = 0u; i < kMaxLoadoutPresets + 3u; ++i) {
            LoadoutPreset extra{};
            extra.name = "Slot " + std::to_string(i);
            reloaded.upsert(extra);
        }
        CHECK(reloaded.size() == kMaxLoadoutPresets);
        CHECK(!reloaded.find_by_name("Slot 0").has_value());
        CHECK(reloaded.find_by_name("Slot " + std::to_string(kMaxLoadoutPresets + 2u)).has_value());
        CHECK(reloaded.remove_by_name("slot " + std::to_string(kMaxLoadoutPresets + 2u)));
        CHECK(reloaded.size() == kMaxLoadoutPresets - 1u);
    }
}

void test_saved_locations() {
    using namespace vise_menu;

    // Sanitization & heading normalization
    {
        SavedLocation raw{};
        raw.name = "";
        raw.zone_name = "";
        raw.x = 99999.0f;
        raw.y = -99999.0f;
        raw.z = std::numeric_limits<float>::quiet_NaN();
        raw.heading_deg = -90.0f;
        const SavedLocation clean = sanitize_saved_location(raw);
        CHECK(clean.zone_name == "Leonida");
        CHECK(clean.name == "Leonida");
        CHECK(clean.x == 50000.0f && clean.y == -50000.0f && clean.z == 0.0f);
        CHECK(std::fabs(clean.heading_deg - 270.0f) < 0.01f);

        SavedLocation wrap{};
        wrap.name = "Pier";
        wrap.heading_deg = 450.0f;
        CHECK(std::fabs(sanitize_saved_location(wrap).heading_deg - 90.0f) < 0.01f);
        wrap.heading_deg = 360.0f;
        CHECK(sanitize_saved_location(wrap).heading_deg == 0.0f);
        wrap.heading_deg = std::numeric_limits<float>::infinity();
        CHECK(sanitize_saved_location(wrap).heading_deg == 0.0f);
    }

    // Store CRUD, auto-naming, non-finite rejection, capacity cap, and atomic file round-trip
    {
        SavedLocationStore store;
        SavedLocation bad{};
        bad.name = "Bad";
        bad.x = std::numeric_limits<float>::quiet_NaN();
        CHECK(!store.add_location(bad).has_value());
        CHECK(!store.add_auto_named(0.0f, std::numeric_limits<float>::infinity(), 0.0f, 0.0f, "Vice").has_value());

        const auto a1 = store.add_auto_named(100.25f, -200.5f, 15.0f, 405.0f, "Vice Beach");
        const auto a2 = store.add_auto_named(110.0f, -210.0f, 16.0f, -45.0f, "Vice Beach");
        CHECK(a1.has_value() && a1->name == "Vice Beach #1" && std::fabs(a1->heading_deg - 45.0f) < 0.01f);
        CHECK(a2.has_value() && a2->name == "Vice Beach #2" && std::fabs(a2->heading_deg - 315.0f) < 0.01f);
        CHECK(store.size() == 2u);

        ScopedTempDir tmp("saved_locations");
        const auto file_path = tmp.path / "saved_locations.json";
        CHECK(store.save_to_file(file_path));

        SavedLocationStore reloaded;
        CHECK(reloaded.load_from_file(file_path));
        CHECK(reloaded.size() == 2u);
        CHECK(reloaded.locations()[0].name == "Vice Beach #1");
        CHECK(reloaded.locations()[0].zone_name == "Vice Beach");
        CHECK(std::fabs(reloaded.locations()[0].x - 100.25f) < 0.02f);
        CHECK(std::fabs(reloaded.locations()[1].heading_deg - 315.0f) < 0.02f);

        // Removing slot #1 lets add_auto_named reuse #1.
        std::string removed;
        CHECK(!reloaded.remove_at(99u, &removed));
        CHECK(reloaded.remove_at(0u, &removed) && removed == "Vice Beach #1");
        const auto reused = reloaded.add_auto_named(1.0f, 2.0f, 3.0f, 0.0f, "Vice Beach");
        CHECK(reused.has_value() && reused->name == "Vice Beach #1");

        CHECK(reloaded.delete_last(&removed) && removed == "Vice Beach #1");
        reloaded.clear();
        CHECK(reloaded.empty() && !reloaded.delete_last());

        // Malformed JSON rejected.
        CHECK(!reloaded.parse_json("not json"));
        CHECK(!reloaded.parse_json("{\"locations\": [123]}"));

        // Capacity cap enforced.
        for (std::size_t i = 0u; i < kMaxSavedLocations; ++i) {
            CHECK(reloaded.add_auto_named(static_cast<float>(i), 0.0f, 0.0f, 0.0f, "Zone").has_value());
        }
        CHECK(reloaded.size() == kMaxSavedLocations);
        CHECK(!reloaded.add_auto_named(99.0f, 0.0f, 0.0f, 0.0f, "Zone").has_value());
    }
}

void test_object_ped_catalog() {
    using namespace vise_menu;

    // parse_model_name_or_hash64
    {
        uint64_t h = 0u;
        std::string label;
        CHECK(!parse_model_name_or_hash64("", h, label));
        CHECK(!parse_model_name_or_hash64("   \t ", h, label));
        CHECK(!parse_model_name_or_hash64("0x", h, label));
        CHECK(!parse_model_name_or_hash64("0x0", h, label));
        CHECK(!parse_model_name_or_hash64("0xZZZZ", h, label));
        CHECK(!parse_model_name_or_hash64("0x12345678901234567", h, label));

        CHECK(parse_model_name_or_hash64("0xB7431D4F0C0A634F", h, label));
        CHECK(h == 0xB7431D4F0C0A634FULL && label == "Jason (player_jason)");

        CHECK(parse_model_name_or_hash64("0x2C99CD370F6D3C78", h, label));
        CHECK(h == 0x2C99CD370F6D3C78ULL && label == "Construction Lift");

        CHECK(parse_model_name_or_hash64("  0X1234ABCD  ", h, label));
        CHECK(h == 0x1234ABCDULL && label == "0x000000001234ABCD");

        CHECK(parse_model_name_or_hash64("  player_jason  ", h, label));
        CHECK(h == natives::model_hash64("player_jason") && label == "player_jason");
    }

    // parse_hash32_or_name
    {
        uint32_t h32 = 0u;
        std::string label;
        CHECK(!parse_hash32_or_name("", h32, label));
        CHECK(!parse_hash32_or_name("   ", h32, label));
        CHECK(!parse_hash32_or_name("0x", h32, label));
        CHECK(!parse_hash32_or_name("0x0", h32, label));
        CHECK(!parse_hash32_or_name("0x123456789", h32, label));
        CHECK(!parse_hash32_or_name("0xGHIJ", h32, label));

        CHECK(parse_hash32_or_name("0x65D316E0", h32, label));
        CHECK(h32 == 0x65D316E0u && label == "0x65D316E0");

        CHECK(parse_hash32_or_name("  outfits  ", h32, label));
        CHECK(h32 == natives::joaat32("outfits") && label == "outfits");
    }

    // evaluate_human_scale_prop_aabb boundary tiers
    {
        int tier = -1;
        float score = 0.0f;

        // Invalid / non-finite / negative dimensions rejected
        CHECK(!evaluate_human_scale_prop_aabb(std::numeric_limits<float>::quiet_NaN(), 1.0f, 1.0f, true, tier, score));
        CHECK(!evaluate_human_scale_prop_aabb(1.0f, std::numeric_limits<float>::infinity(), 1.0f, true, tier, score));
        CHECK(!evaluate_human_scale_prop_aabb(-0.1f, 1.0f, 1.0f, true, tier, score));

        // Global rejection bounds (< 0.08m or > 14.0m)
        CHECK(!evaluate_human_scale_prop_aabb(0.079f, 0.05f, 0.05f, true, tier, score));
        CHECK(!evaluate_human_scale_prop_aabb(14.01f, 1.0f, 1.0f, true, tier, score));

        // CModelInfo fallback tighter bounds [0.25m, 12.0m]
        CHECK(!evaluate_human_scale_prop_aabb(0.24f, 0.20f, 0.20f, false, tier, score));
        CHECK(!evaluate_human_scale_prop_aabb(12.01f, 1.0f, 1.0f, false, tier, score));
        CHECK(evaluate_human_scale_prop_aabb(0.24f, 0.20f, 0.20f, true, tier, score) && tier == 2);
        CHECK(evaluate_human_scale_prop_aabb(12.01f, 1.0f, 1.0f, true, tier, score) && tier == 2);

        // Tier 0: sweet-spot solid human-scale props (max_dim in [0.55, 4.5], min_dim >= 0.12)
        float peak_score = 0.0f;
        CHECK(evaluate_human_scale_prop_aabb(1.4f, 1.0f, 1.0f, true, tier, peak_score));
        CHECK(tier == 0 && std::isfinite(peak_score));

        CHECK(evaluate_human_scale_prop_aabb(0.55f, 0.12f, 0.20f, false, tier, score));
        CHECK(tier == 0);

        float edge_score = 0.0f;
        CHECK(evaluate_human_scale_prop_aabb(4.5f, 0.12f, 1.0f, false, tier, edge_score));
        CHECK(tier == 0 && peak_score > edge_score);

        // Tier 1: max_dim in [0.25, 7.0] outside Tier 0
        CHECK(evaluate_human_scale_prop_aabb(1.5f, 1.0f, 0.05f, true, tier, score) && tier == 1);  // thin panel
        CHECK(evaluate_human_scale_prop_aabb(0.40f, 0.30f, 0.25f, false, tier, score) && tier == 1);
        CHECK(evaluate_human_scale_prop_aabb(7.0f, 1.5f, 1.5f, false, tier, score) && tier == 1);

        // Tier 2: accepted extremes (world [0.08, 0.25) or (7.0, 14.0]; CModelInfo (7.0, 12.0])
        CHECK(evaluate_human_scale_prop_aabb(0.08f, 0.08f, 0.08f, true, tier, score) && tier == 2);
        CHECK(evaluate_human_scale_prop_aabb(10.0f, 2.0f, 2.0f, false, tier, score) && tier == 2);
        CHECK(evaluate_human_scale_prop_aabb(14.0f, 1.0f, 1.0f, true, tier, score) && tier == 2);
    }

    // Verified static catalog invariants
    CHECK(kVerifiedPropCatalog.size() == 2u);
    CHECK(kVerifiedPedCatalog.size() == 6u);
    CHECK(kWardrobeStripTags.size() == 10u);
    CHECK(kFacialMoodPresets.size() == 10u);
    CHECK(kFacialMoodPresets[0].mood_hash == 0u);
}

void test_wardrobe_and_ped_catalog_data() {
    using namespace vise_menu;

    // ped_catalog_data invariants
    {
        using namespace vise_menu::ped_catalog;

        CHECK(kPedCategories.size() == 9u);
        CHECK(kPedCatalog.size() == 2319u);
        CHECK(find_ped_catalog_entry(0u) == nullptr);
        CHECK(std::string_view(lookup_ped_catalog_name(0u)).empty());
        CHECK(find_ped_catalog_entry(0x0102030405060708ULL) == nullptr);

        uint32_t expected_first = 0u;
        for (uint8_t cat_idx = 0u; cat_idx < static_cast<uint8_t>(kPedCategories.size()); ++cat_idx) {
            const auto& cat = kPedCategories[cat_idx];
            CHECK(cat.name != nullptr && std::string_view(cat.name).size() > 0u);
            CHECK(cat.first_index == expected_first);
            CHECK(cat.count > 0u);
            for (uint32_t i = cat.first_index; i < cat.first_index + cat.count; ++i) {
                CHECK(i < kPedCatalog.size());
                CHECK(kPedCatalog[i].category_idx == cat_idx);
            }
            expected_first += cat.count;
        }
        CHECK(expected_first == kPedCatalog.size());

        for (const auto& entry : kPedCatalog) {
            CHECK(entry.name != nullptr && std::string_view(entry.name).size() > 0u);
            CHECK(entry.model_hash64 != 0u);
            const auto* found = find_ped_catalog_entry(entry.model_hash64);
            CHECK(found != nullptr && found->model_hash64 == entry.model_hash64);
            CHECK(std::string_view(lookup_ped_catalog_name(entry.model_hash64)).size() > 0u);
        }

        // lookup_known_ped_name falls back to ped_catalog_data for non-protagonist NPCs
        CHECK(std::string_view(lookup_known_ped_name(kPedCatalog[6].model_hash64)) == kPedCatalog[6].name);
    }

    // wardrobe_catalog_data invariants
    {
        using namespace vise_menu::wardrobe_catalog;

        CHECK(kWardrobeCategories.size() == 43u);
        CHECK(kWardrobeItems.size() == 6311u);
        CHECK(find_wardrobe_item(0u) == nullptr);
        CHECK(find_wardrobe_item(0xDEADBEEFu) == nullptr);

        for (const auto& cat : kWardrobeCategories) {
            CHECK(cat.name != nullptr && std::string_view(cat.name).size() > 0u);
            CHECK(cat.group <= 1u);
        }

        bool saw_variant_item = false;
        bool saw_unnamed_item = false;
        for (const auto& item : kWardrobeItems) {
            CHECK(item.item_hash != 0u);
            CHECK(item.category_idx < kWardrobeCategories.size());
            CHECK(item.name_idx < kWardrobeStrings.size());
            CHECK(item.variant_idx < kWardrobeStrings.size());
            CHECK(item.gender <= 2u);

            const auto* found = find_wardrobe_item(item.item_hash);
            CHECK(found != nullptr && found->item_hash == item.item_hash);

            if (!saw_variant_item && item.variant_idx != 0u) {
                const std::string lbl = format_wardrobe_item_label(item);
                CHECK(!lbl.empty() && lbl.find(" (") != std::string::npos);
                saw_variant_item = true;
            }
            if (!saw_unnamed_item && item.name_idx == 0u) {
                const std::string lbl = format_wardrobe_item_label(item);
                CHECK(lbl.rfind("Item 0x", 0u) == 0u || lbl.rfind("Outfit 0x", 0u) == 0u);
                saw_unnamed_item = true;
            }
        }
        CHECK(saw_variant_item);
        CHECK(saw_unnamed_item);

        // Gender matching logic
        const WardrobeCatalogItem unisex{1u, 0u, 0u, 0u, 0u};
        const WardrobeCatalogItem male{2u, 0u, 0u, 0u, 1u};
        const WardrobeCatalogItem female{3u, 0u, 0u, 0u, 2u};
        CHECK(item_matches_gender(unisex, true, false) && item_matches_gender(unisex, false, false));
        CHECK(item_matches_gender(male, true, false) && !item_matches_gender(male, false, false));
        CHECK(item_matches_gender(male, false, true));
        CHECK(!item_matches_gender(female, true, false) && item_matches_gender(female, false, false));
        CHECK(item_matches_gender(female, true, true));
    }
}

void test_wardrobe_logic() {
    using namespace vise_menu;
    using namespace vise_menu::wardrobe_logic;

    // 1. Container selection: Lucia requested when only Jason exists must fail cleanly.
    struct MockContainer {
        bool is_male = true;
    };
    const std::vector<MockContainer> empty_containers{};
    CHECK(!select_wardrobe_container_index(empty_containers, 0, false).has_value());
    CHECK(!select_wardrobe_container_index(empty_containers, 1, true).has_value());
    CHECK(!select_wardrobe_container_index(empty_containers, -1, true).has_value());

    const std::vector<MockContainer> jason_only{{true}};
    CHECK(!select_wardrobe_container_index(jason_only, /*want_male=*/0, /*resolved_is_male=*/false).has_value());
    const auto jason_exact = select_wardrobe_container_index(jason_only, /*want_male=*/1, /*resolved_is_male=*/false);
    CHECK(jason_exact.has_value() && *jason_exact == 0u);
    const auto auto_fallback = select_wardrobe_container_index(jason_only, /*want_male=*/-1, /*resolved_is_male=*/false);
    CHECK(auto_fallback.has_value() && *auto_fallback == 0u);

    const std::vector<MockContainer> lucia_only{{false}};
    CHECK(!select_wardrobe_container_index(lucia_only, /*want_male=*/1, /*resolved_is_male=*/true).has_value());
    const auto lucia_exact = select_wardrobe_container_index(lucia_only, /*want_male=*/0, /*resolved_is_male=*/true);
    CHECK(lucia_exact.has_value() && *lucia_exact == 0u);

    const std::vector<MockContainer> both_protags{{true}, {false}};
    const auto pick_lucia = select_wardrobe_container_index(both_protags, /*want_male=*/0, /*resolved_is_male=*/true);
    CHECK(pick_lucia.has_value() && *pick_lucia == 1u);
    const auto pick_jason = select_wardrobe_container_index(both_protags, /*want_male=*/1, /*resolved_is_male=*/false);
    CHECK(pick_jason.has_value() && *pick_jason == 0u);
    const auto auto_lucia = select_wardrobe_container_index(both_protags, /*want_male=*/-1, /*resolved_is_male=*/false);
    CHECK(auto_lucia.has_value() && *auto_lucia == 1u);

    // 2. Layered shirt + full-body jumpsuit stripping (no unequipped==0 gate, no duplicates, body protected).
    struct MockItem {
        uint32_t item_hash = 0u;
        bool worn = false;
    };
    constexpr uint32_t kShirtHash    = 0x11110001u;
    constexpr uint32_t kJumpsuitHash = 0x11110002u;
    constexpr uint32_t kPantsHash    = 0x11110003u;
    constexpr uint32_t kHatHash      = 0x11110004u;
    constexpr uint32_t kUnwornShirt  = 0x11110005u;

    const auto lookup_cat = [](uint32_t h) noexcept -> std::optional<uint16_t> {
        switch (h) {
            case kShirtHash:    return static_cast<uint16_t>(0u);  // T-Shirts & Tops
            case kJumpsuitHash: return static_cast<uint16_t>(8u);  // Dresses & Jumpsuits (full-body)
            case kPantsHash:    return static_cast<uint16_t>(10u); // Pants
            case kHatHash:      return static_cast<uint16_t>(17u); // Hats & Caps
            case kUnwornShirt:  return static_cast<uint16_t>(1u);  // Shirts
            default:            return std::nullopt;
        }
    };

    const std::vector<MockItem> layered_items{
        {kWardrobeBodyFemaleItem, true}, // idx 0: body (must never be stripped)
        {kShirtHash,              true}, // idx 1: layered shirt
        {kJumpsuitHash,           true}, // idx 2: full-body jumpsuit
        {kPantsHash,              true}, // idx 3: pants
        {kHatHash,                true}, // idx 4: hat
        {kUnwornShirt,           false}, // idx 5: unworn shirt
    };

    const auto strip_shirt = plan_wardrobe_strip(layered_items, natives::joaat32("shirts_full"), true, lookup_cat);
    CHECK(strip_shirt.affects_full_body);
    CHECK(strip_shirt.should_clear_story_overrides);
    CHECK(strip_shirt.item_indices.size() == 2u);
    CHECK(strip_shirt.item_indices[0] == 1u && strip_shirt.item_indices[1] == 2u);

    const auto strip_pants = plan_wardrobe_strip(layered_items, natives::joaat32("pants"), true, lookup_cat);
    CHECK(strip_pants.affects_full_body);
    CHECK(strip_pants.item_indices.size() == 2u);
    CHECK(strip_pants.item_indices[0] == 2u && strip_pants.item_indices[1] == 3u);

    const auto strip_outfits = plan_wardrobe_strip(layered_items, natives::joaat32("outfits"), true, lookup_cat);
    CHECK(strip_outfits.affects_full_body);
    CHECK(strip_outfits.item_indices.size() == 1u && strip_outfits.item_indices[0] == 2u);

    const auto strip_hats = plan_wardrobe_strip(layered_items, natives::joaat32("hats"), true, lookup_cat);
    CHECK(!strip_hats.affects_full_body);
    CHECK(strip_hats.should_clear_story_overrides);
    CHECK(strip_hats.item_indices.size() == 1u && strip_hats.item_indices[0] == 4u);

    const std::vector<MockItem> body_only{{kWardrobeBodyMaleItem, true}};
    const auto strip_hat_empty = plan_wardrobe_strip(body_only, natives::joaat32("hats"), true, lookup_cat);
    CHECK(strip_hat_empty.item_indices.empty() && !strip_hat_empty.should_clear_story_overrides);
    const auto strip_outfit_empty = plan_wardrobe_strip(body_only, natives::joaat32("outfits"), true, lookup_cat);
    CHECK(strip_outfit_empty.item_indices.empty() && strip_outfit_empty.should_clear_story_overrides);
    const auto strip_outfit_noclear = plan_wardrobe_strip(body_only, natives::joaat32("outfits"), false, lookup_cat);
    CHECK(strip_outfit_noclear.item_indices.empty() && !strip_outfit_noclear.should_clear_story_overrides);

    // 3. kWardrobeStripTags category mapping coverage and invariants.
    CHECK(kWardrobeStripTags.size() == 10u);
    std::unordered_set<uint32_t> seen_tags;
    for (const auto& entry : kWardrobeStripTags) {
        CHECK(entry.tag_name != nullptr && entry.display_name != nullptr);
        CHECK(entry.tag_hash == natives::joaat32(entry.tag_name));
        CHECK(seen_tags.insert(entry.tag_hash).second);

        int matched_clothing = 0;
        for (uint16_t cat = 0u; cat <= 29u; ++cat) {
            if (wardrobe_category_matches_strip_tag(entry.tag_hash, cat)) {
                ++matched_clothing;
            }
        }
        CHECK(matched_clothing > 0);

        // Hair & body categories (31..42) must never be matched by clothing strip tags.
        for (uint16_t cat = 31u; cat <= 42u; ++cat) {
            CHECK(!wardrobe_category_matches_strip_tag(entry.tag_hash, cat));
            CHECK(!wardrobe_category_should_strip(entry.tag_hash, cat));
        }
    }

    // Every clothing category 0..29 maps to exactly one kWardrobeStripTags entry.
    for (uint16_t cat = 0u; cat <= 29u; ++cat) {
        int owners = 0;
        for (const auto& entry : kWardrobeStripTags) {
            if (wardrobe_category_matches_strip_tag(entry.tag_hash, cat)) {
                ++owners;
            }
        }
        CHECK(owners == 1);
    }

    CHECK(strip_tag_affects_full_body(natives::joaat32("outfits")));
    CHECK(strip_tag_affects_full_body(natives::joaat32("shirts_full")));
    CHECK(strip_tag_affects_full_body(natives::joaat32("pants")));
    CHECK(!strip_tag_affects_full_body(natives::joaat32("hats")));
    CHECK(!strip_tag_affects_full_body(natives::joaat32("coats")));
    CHECK(!wardrobe_category_matches_strip_tag(0u, 0u));
    CHECK(!wardrobe_category_matches_strip_tag(natives::joaat32("unknown_slot"), 8u));

    // Body-place conflict resolution & live-dressing piece list assembly.
    CHECK(wardrobe_categories_conflict(0u, 1u));   // T-Shirt vs Shirt (both kPlaceTop)
    CHECK(wardrobe_categories_conflict(0u, 6u));   // Bra replaces Top so it shows
    CHECK(!wardrobe_categories_conflict(6u, 0u));  // Top layers over Bra
    CHECK(wardrobe_categories_conflict(1u, 8u));   // Dress replaces Shirt
    CHECK(wardrobe_categories_conflict(11u, 8u));  // Dress replaces Shorts
    CHECK(!wardrobe_categories_conflict(1u, 11u)); // Shirt and Shorts coexist
    CHECK(!wardrobe_categories_conflict(1u, 31u)); // Hair never conflicts with Shirt
    CHECK(wardrobe_categories_conflict(31u, 31u)); // Hair replaces Hair
    CHECK(!wardrobe_categories_conflict(31u, 32u));// Hairstyle and Hair Color coexist

    // MetaPed category mapping: clothing populates categories, hair/hair color stays empty.
    {
        std::vector<uint32_t> shirt_cats;
        append_metaped_categories_for_wardrobe_category(1u, shirt_cats);
        CHECK(!shirt_cats.empty());
        std::vector<uint32_t> hair_cats;
        append_metaped_categories_for_wardrobe_category(31u, hair_cats);
        append_metaped_categories_for_wardrobe_category(32u, hair_cats);
        CHECK(hair_cats.empty());
    }

    // Session live-dressed list replaces conflicting pieces while preserving non-conflicting
    // worn inventory pieces and never including base body items.
    {
        struct MockInvItem { uint32_t item_hash; bool worn; };
        const std::vector<MockInvItem> inv_items = {
            {kWardrobeBodyFemaleItem, true},
            {0x1001u, true}, // worn tank top (cat 0)
            {0x1002u, true}, // worn shorts (cat 11)
            {0x1003u, true}, // worn shoes (cat 15)
            {0x1004u, false}, // unworn jacket (cat 4)
        };
        auto lookup = [](uint32_t h) -> std::optional<uint16_t> {
            switch (h) {
                case 0x1001u: return uint16_t{0u};
                case 0x1002u: return uint16_t{11u};
                case 0x1003u: return uint16_t{15u};
                case 0x1004u: return uint16_t{4u};
                case 0x2001u: return uint16_t{1u};  // Classic Fit Shirt (cat 1)
                case 0x2002u: return uint16_t{32u}; // Ash Blonde hair color (cat 32)
                case 0x2003u: return uint16_t{8u};  // Dress (cat 8)
                default: return std::nullopt;
            }
        };
        std::vector<uint32_t> session;
        // 1. Equip unowned shirt -> replaces worn tank top (0x1001), keeps shorts & shoes.
        auto p1 = build_live_dress_piece_list(inv_items, session, 0x2001u, true, lookup);
        CHECK(session.size() == 1u && session[0] == 0x2001u);
        CHECK(p1.size() == 3u);
        CHECK(std::find(p1.begin(), p1.end(), 0x2001u) != p1.end());
        CHECK(std::find(p1.begin(), p1.end(), 0x1002u) != p1.end());
        CHECK(std::find(p1.begin(), p1.end(), 0x1003u) != p1.end());
        CHECK(std::find(p1.begin(), p1.end(), 0x1001u) == p1.end());
        CHECK(std::find(p1.begin(), p1.end(), kWardrobeBodyFemaleItem) == p1.end());

        // 2. Equip unowned hair color -> keeps new shirt + shorts + shoes.
        auto p2 = build_live_dress_piece_list(inv_items, session, 0x2002u, true, lookup);
        CHECK(session.size() == 2u);
        CHECK(p2.size() == 4u);
        CHECK(std::find(p2.begin(), p2.end(), 0x2001u) != p2.end());
        CHECK(std::find(p2.begin(), p2.end(), 0x2002u) != p2.end());

        // 3. Equip dress -> replaces both new shirt and worn shorts, keeps hair color & shoes,
        //    and places the newly selected item (0x2003u) LAST so LookFillItem applies it last.
        auto p3 = build_live_dress_piece_list(inv_items, session, 0x2003u, true, lookup);
        CHECK(session.size() == 2u);
        CHECK(std::find(p3.begin(), p3.end(), 0x2003u) != p3.end());
        CHECK(!p3.empty() && p3.back() == 0x2003u);
        CHECK(std::find(p3.begin(), p3.end(), 0x2002u) != p3.end());
        CHECK(std::find(p3.begin(), p3.end(), 0x1003u) != p3.end());
        CHECK(std::find(p3.begin(), p3.end(), 0x2001u) == p3.end());
        CHECK(std::find(p3.begin(), p3.end(), 0x1002u) == p3.end());

        // 4. Cross-category cleanup helper strips conflicting OTHER categories without
        //    stripping the target item's own category (preventing topless flash on Shirt->Shirt).
        std::vector<uint32_t> shirt_other;
        append_conflicting_other_metaped_categories(1u /*Shirts*/, shirt_other);
        CHECK(std::find(shirt_other.begin(), shirt_other.end(), 0x1B3E549Cu /*shirts*/) == shirt_other.end());
        CHECK(std::find(shirt_other.begin(), shirt_other.end(), 0x3F50F104u /*tanktops*/) != shirt_other.end());
        CHECK(std::find(shirt_other.begin(), shirt_other.end(), 0xB7174333u /*tshirts*/) != shirt_other.end());

        std::vector<uint32_t> pants_other;
        append_conflicting_other_metaped_categories(10u /*Pants*/, pants_other);
        CHECK(std::find(pants_other.begin(), pants_other.end(), 0x1D4C528Au /*pants*/) == pants_other.end());
        CHECK(std::find(pants_other.begin(), pants_other.end(), 0x917311A8u /*shorts*/) != pants_other.end());
    }
}

void test_carry_smoothing_and_sanitization() {
    using namespace vise_menu;

    const double qnan = std::numeric_limits<double>::quiet_NaN();
    const double pinf = std::numeric_limits<double>::infinity();
    const double ninf = -std::numeric_limits<double>::infinity();
    const float  fnan = std::numeric_limits<float>::quiet_NaN();
    const float  finf = std::numeric_limits<float>::infinity();

    CHECK(sanitize_carry_dt(qnan) == 0.0);
    CHECK(sanitize_carry_dt(pinf) == 0.0);
    CHECK(sanitize_carry_dt(ninf) == 0.0);
    CHECK(sanitize_carry_dt(-0.5) == 0.0);
    CHECK(sanitize_carry_dt(0.0) == 0.0);
    CHECK(std::fabs(sanitize_carry_dt(0.016) - 0.016) < 1e-12);
    CHECK(std::fabs(sanitize_carry_dt(5.0) - kMaxCarrySmoothDt) < 1e-12);

    // Initial snap when has_pos is false.
    vise::Vec3 hold{0.0f, 0.0f, 0.0f};
    bool has_pos = false;
    const vise::Vec3 target1{10.0f, 20.0f, 30.0f};
    CHECK(step_carry_hold_position(hold, has_pos, target1, 0.016));
    CHECK(has_pos && is_finite_vec3(hold));
    CHECK(hold.x == 10.0f && hold.y == 20.0f && hold.z == 30.0f);

    // Smooth step with normal dt moves strictly toward target2.
    const vise::Vec3 target2{20.0f, 20.0f, 30.0f};
    CHECK(step_carry_hold_position(hold, has_pos, target2, 0.016));
    CHECK(is_finite_vec3(hold));
    CHECK(hold.x > 10.0f && hold.x < 20.0f);

    // NaN dt must not propagate NaN into hold_pos.
    const vise::Vec3 target3{42.0f, -15.0f, 7.5f};
    CHECK(step_carry_hold_position(hold, has_pos, target3, qnan));
    CHECK(is_finite_vec3(hold));
    CHECK(hold.x == 42.0f && hold.y == -15.0f && hold.z == 7.5f);

    // +Inf, -Inf, and negative dt snap cleanly without producing non-finite coords.
    const vise::Vec3 target4{1.0f, 2.0f, 3.0f};
    CHECK(step_carry_hold_position(hold, has_pos, target4, pinf));
    CHECK(is_finite_vec3(hold) && hold.x == 1.0f);
    const vise::Vec3 target5{4.0f, 5.0f, 6.0f};
    CHECK(step_carry_hold_position(hold, has_pos, target5, ninf));
    CHECK(is_finite_vec3(hold) && hold.x == 4.0f);
    const vise::Vec3 target6{7.0f, 8.0f, 9.0f};
    CHECK(step_carry_hold_position(hold, has_pos, target6, -1.0));
    CHECK(is_finite_vec3(hold) && hold.x == 7.0f);

    // Large finite dt clamps to 0.1s.
    hold = {0.0f, 0.0f, 0.0f};
    has_pos = true;
    CHECK(step_carry_hold_position(hold, has_pos, vise::Vec3{10.0f, 0.0f, 0.0f}, 5.0));
    const float expected_x = 10.0f * (1.0f - std::exp(-kCarrySmoothRate * static_cast<float>(kMaxCarrySmoothDt)));
    CHECK(is_finite_vec3(hold) && std::fabs(hold.x - expected_x) < 1e-4f);

    // Corrupted hold_pos recovers cleanly to finite target.
    hold = {fnan, finf, -finf};
    has_pos = true;
    CHECK(step_carry_hold_position(hold, has_pos, target1, 0.016));
    CHECK(is_finite_vec3(hold) && hold.x == 10.0f && hold.y == 20.0f && hold.z == 30.0f);

    // Non-finite target_pos is rejected without corrupting existing hold_pos.
    CHECK(!step_carry_hold_position(hold, has_pos, vise::Vec3{fnan, 0.0f, 0.0f}, 0.016));
    CHECK(is_finite_vec3(hold) && hold.x == 10.0f);
    CHECK(!step_carry_hold_position(hold, has_pos, vise::Vec3{0.0f, finf, 0.0f}, 0.016));
    CHECK(is_finite_vec3(hold) && hold.y == 20.0f);

    // Extreme coordinate delta that overflows float subtraction falls back cleanly.
    const float fmax = std::numeric_limits<float>::max();
    hold = {-fmax, 0.0f, 0.0f};
    has_pos = true;
    CHECK(step_carry_hold_position(hold, has_pos, vise::Vec3{fmax, 1.0f, 2.0f}, 0.016));
    CHECK(is_finite_vec3(hold) && hold.x == fmax);
}

void test_replaced_ped_action() {
    using vise_menu::ReplacedPedAction;
    using vise_menu::classify_replaced_player_ped;

    CHECK(classify_replaced_player_ped(false, false, false) == ReplacedPedAction::None);
    CHECK(classify_replaced_player_ped(false, false, true) == ReplacedPedAction::None);
    CHECK(classify_replaced_player_ped(true, true, true) == ReplacedPedAction::None);
    CHECK(classify_replaced_player_ped(true, true, false) == ReplacedPedAction::None);
    CHECK(classify_replaced_player_ped(true, false, true) == ReplacedPedAction::ParkStoryProtagonist);
    CHECK(classify_replaced_player_ped(true, false, false) == ReplacedPedAction::DeleteMorphedPed);
    CHECK(vise_menu::kScriptTokenScanBatchesPerCall >= 8u);
    CHECK(vise_menu::kScriptTokenScanBatchesPerCall <= 64u);
}

void test_script_task_token_cache() {
    using namespace vise_menu;

    ScriptTaskTokenCache<4u> cache;
    constexpr std::uintptr_t kProgA = 0x100000u;
    constexpr std::uintptr_t kProgB = 0x200000u;
    constexpr std::uintptr_t kTab1  = 0x500000u;
    constexpr std::uintptr_t kTab2  = 0x600000u;
    constexpr std::uint64_t  kHash1 = 0x1111222233334444ull;
    constexpr std::uint64_t  kHash2 = 0x5555666677778888ull;

    CHECK(cache.lookup(kProgA, kTab1, 4u, kHash1) == 0u);

    // Zero / invalid keys or token are ignored.
    cache.insert(0u, kTab1, 4u, kHash1, 10u);
    cache.insert(kProgA, 0u, 4u, kHash1, 10u);
    cache.insert(kProgA, kTab1, 0u, kHash1, 10u);
    cache.insert(kProgA, kTab1, 4u, 0u, 10u);
    cache.insert(kProgA, kTab1, 4u, kHash1, 0u);
    CHECK(cache.lookup(kProgA, kTab1, 4u, kHash1) == 0u);

    // Exact match hits.
    cache.insert(kProgA, kTab1, 4u, kHash1, 42u);
    CHECK(cache.lookup(kProgA, kTab1, 4u, kHash1) == 42u);

    // Mismatch on prog, tab, range_count, or hash must miss.
    CHECK(cache.lookup(kProgB, kTab1, 4u, kHash1) == 0u);
    CHECK(cache.lookup(kProgA, kTab2, 4u, kHash1) == 0u);
    CHECK(cache.lookup(kProgA, kTab1, 5u, kHash1) == 0u);
    CHECK(cache.lookup(kProgA, kTab1, 4u, kHash2) == 0u);

    // Reused scrProgram* address with new tab or range_count updates in place.
    cache.insert(kProgA, kTab2, 6u, kHash1, 99u);
    CHECK(cache.lookup(kProgA, kTab1, 4u, kHash1) == 0u);
    CHECK(cache.lookup(kProgA, kTab2, 6u, kHash1) == 99u);

    // Ring buffer wrap-around evicts oldest slot cleanly.
    cache.insert(kProgB, kTab1, 2u, kHash1, 101u);
    cache.insert(kProgB, kTab1, 2u, kHash2, 102u);
    cache.insert(0x300000u, kTab1, 3u, kHash1, 103u);
    cache.insert(0x400000u, kTab1, 3u, kHash1, 104u); // evicts slot 0 (kProgA, kHash1)
    CHECK(cache.lookup(kProgA, kTab2, 6u, kHash1) == 0u);
    CHECK(cache.lookup(kProgB, kTab1, 2u, kHash1) == 101u);
    CHECK(cache.lookup(0x400000u, kTab1, 3u, kHash1) == 104u);

    cache.clear();
    CHECK(cache.lookup(0x400000u, kTab1, 3u, kHash1) == 0u);
}


void test_fuzzer_ub_and_control_char_regressions() {
    using namespace vise_menu;

    // 1. MenuSettingsStore: 1e308 in ui/tuning/bookmarks must not trigger float-cast-overflow
    //    and bookmarks with non-finite/out-of-float-range coordinates must be rejected.
    {
        MenuProfileData parsed{};
        const char* repro1 =
            "{\"ui\":{\"theme\":1e308,\"width\":1e308},"
            "\"bookmarks\":[{\"name\":\"X\",\"x\":1e308,\"y\":0,\"z\":0}]}";
        CHECK(MenuSettingsStore::parse_json(repro1, parsed));
        CHECK(parsed.ui.theme >= 0 && parsed.ui.theme < static_cast<int>(ThemeId::Count));
        CHECK(std::isfinite(parsed.ui.width) && parsed.ui.width >= 0.18f && parsed.ui.width <= 0.30f);
        CHECK(parsed.bookmarks.empty());

        // Extreme positive/negative doubles across ui, tuning, and mixed bookmarks.
        MenuProfileData parsed2{};
        const char* repro1b =
            "{\"ui\":{\"theme\":-1e308,\"pos_x\":1e308,\"pos_y\":-1e308,\"ui_scale\":1e308,"
            "\"menu_opacity\":1e308,\"toggle_vk\":1e308,\"gamepad_combo\":1e308},"
            "\"tuning\":{\"fast_run_mult\":1e308,\"boost_speed\":-1e308,\"longarm_carry_limit\":1e308,"
            "\"noclip_speed\":1e308,\"freecam_speed\":1e308,\"noclip_hotkey_vk\":1e308,"
            "\"freecam_hotkey_vk\":-1e308,\"waypoint_tp_hotkey_vk\":1e308,"
            "\"heal_hotkey_vk\":1e308,\"firstperson_hotkey_vk\":1e308},"
            "\"bookmarks\":["
            "{\"name\":\"BadX\",\"x\":1e308,\"y\":0,\"z\":0},"
            "{\"name\":\"BadY\",\"x\":0,\"y\":-1e308,\"z\":0},"
            "{\"name\":\"BadZ\",\"x\":0,\"y\":0,\"z\":1e308},"
            "{\"name\":\"Valid\",\"x\":12.5,\"y\":-4.0,\"z\":3.25,\"heading_rad\":1e308}"
            "]}";
        CHECK(MenuSettingsStore::parse_json(repro1b, parsed2));
        CHECK(parsed2.bookmarks.size() == 1u);
        CHECK(parsed2.bookmarks[0].name == "Valid");
        CHECK(std::isfinite(parsed2.bookmarks[0].x) && parsed2.bookmarks[0].x == 12.5f);
        CHECK(std::isfinite(parsed2.bookmarks[0].y) && parsed2.bookmarks[0].y == -4.0f);
        CHECK(std::isfinite(parsed2.bookmarks[0].z) && parsed2.bookmarks[0].z == 3.25f);
        CHECK(std::isfinite(parsed2.bookmarks[0].heading_rad) && parsed2.bookmarks[0].heading_rad == 0.0f);
    }

    // 2. VehicleFavoritesStore: 1e308 in top_speed_mult and lights_mode must not trigger UB.
    {
        VehicleFavoritesStore store;
        const char* repro2 =
            "{\"presets\":[{\"name\":\"P\",\"model\":\"adder\",\"top_speed_mult\":1e308,\"lights_mode\":1e308}]}";
        CHECK(store.parse_json(repro2));
        CHECK(store.presets().size() == 1u);
        const auto& pr = store.presets()[0];
        CHECK(pr.name == "P");
        CHECK(pr.model == "adder");
        CHECK(std::isfinite(pr.top_speed_mult) && pr.top_speed_mult == 1.0f);
        CHECK(pr.lights_mode == 0);

        VehicleFavoritesStore reloaded;
        CHECK(reloaded.parse_json(store.serialize_json()));
        CHECK(reloaded.presets().size() == 1u);
        CHECK(reloaded.presets()[0].top_speed_mult == 1.0f);
        CHECK(reloaded.presets()[0].lights_mode == 0);
    }

    // 3. VehicleFavoritesStore: control bytes (< 0x20, e.g. NUL) in favorites/presets/recent
    //    must be stripped during parse_json so serialize_json + parse_json round-trips losslessly.
    {
        VehicleFavoritesStore store;
        const std::string repro3(
            "{\"favorites\":[\"adder\",\"ZENTORNO\",\" \x00 \"]}",
            sizeof("{\"favorites\":[\"adder\",\"ZENTORNO\",\" \x00 \"]}") - 1u);
        CHECK(store.parse_json(repro3));
        CHECK(store.favorites().size() == 2u);
        CHECK(store.favorites()[0] == "adder");
        CHECK(store.favorites()[1] == "zentorno");

        VehicleFavoritesStore reloaded;
        const std::string serialized = store.serialize_json();
        CHECK(reloaded.parse_json(serialized));
        CHECK(reloaded.favorites() == store.favorites());

        // Also verify embedded control chars in preset name/display_name and recent entries.
        const char repro3b_raw[] =
            "{\"favorites\":[\" \x01" "adder\x00 \"],"
            "\"presets\":[{\"name\":\" \x00" "P\x07 \",\"model\":\" \x02" "adder\x00 \",\"display_name\":\"\x00\"}],"
            "\"recent\":[{\"model\":\"adder\",\"display_name\":\" \x00 \x1f \"}]}";
        const std::string repro3b(repro3b_raw, sizeof(repro3b_raw) - 1u);
        VehicleFavoritesStore store2;
        CHECK(store2.parse_json(repro3b));
        CHECK(store2.favorites().size() == 1u && store2.favorites()[0] == "adder");
        CHECK(store2.presets().size() == 1u);
        CHECK(store2.presets()[0].name == "P");
        CHECK(store2.presets()[0].model == "adder");
        CHECK(store2.presets()[0].display_name == "adder");
        CHECK(store2.recent_spawns().size() == 1u);
        CHECK(store2.recent_spawns()[0].model == "adder");
        CHECK(store2.recent_spawns()[0].display_name == "adder");

        VehicleFavoritesStore reloaded2;
        CHECK(reloaded2.parse_json(store2.serialize_json()));
        CHECK(reloaded2.favorites() == store2.favorites());
        CHECK(reloaded2.presets().size() == 1u && reloaded2.presets()[0].name == "P");
        CHECK(reloaded2.recent_spawns().size() == 1u && reloaded2.recent_spawns()[0].display_name == "adder");
    }

    // 4. SavedLocationStore: 1e308 coordinates are rejected and 1e308 heading_deg defaults to 0.
    {
        SavedLocationStore store;
        const char* repro4 =
            "{\"locations\":["
            "{\"name\":\"Bad\",\"x\":1e308,\"y\":0,\"z\":0},"
            "{\"name\":\"Good\",\"x\":10.0,\"y\":20.0,\"z\":30.0,\"heading_deg\":1e308}"
            "]}";
        CHECK(store.parse_json(repro4));
        CHECK(store.size() == 1u);
        CHECK(store.locations()[0].name == "Good");
        CHECK(std::isfinite(store.locations()[0].x) && store.locations()[0].x == 10.0f);
        CHECK(std::isfinite(store.locations()[0].heading_deg) && store.locations()[0].heading_deg == 0.0f);
    }

    // 5. LoadoutPresetStore: 1e308 in float/u32/position fields must not trigger UB.
    {
        LoadoutPresetStore store;
        const char* repro5 =
            "{\"loadouts\":[{"
            "\"name\":\"Extreme\",\"vehicle_model\":\"adder\","
            "\"paint_primary_mod_hash\":1e308,\"paint_secondary_mod_hash\":-5,"
            "\"primary_weapon_hash\":1e308,\"fast_run_mult\":1e308,"
            "\"has_position\":true,\"pos_x\":1e308,\"pos_y\":0,\"pos_z\":0,\"heading_rad\":1e308"
            "}]}";
        CHECK(store.parse_json(repro5));
        CHECK(store.size() == 1u);
        const auto& lp = store.presets()[0];
        CHECK(lp.name == "Extreme");
        CHECK(lp.paint_primary_mod_hash == 0u);
        CHECK(lp.paint_secondary_mod_hash == 0u);
        CHECK(lp.primary_weapon_hash == 0u);
        CHECK(std::isfinite(lp.fast_run_mult) && lp.fast_run_mult == 1.0f);
        CHECK(!lp.has_position);
        CHECK(std::isfinite(lp.pos_x) && lp.pos_x == 0.0f);
        CHECK(std::isfinite(lp.heading_rad) && lp.heading_rad == 0.0f);
    }
}

void test_world_poi_and_scenario_catalogs_portable() {
    using namespace vise_menu;

    CHECK(kWorldPoiCategories.size() == 16u);
    CHECK(kWorldPoiCatalog.size() == 2757u);
    std::size_t poi_total = 0u;
    for (const auto& cat : kWorldPoiCategories) {
        CHECK(cat.count > 0u);
        std::size_t matched = 0u;
        for (const auto& entry : kWorldPoiCatalog) {
            if (std::string_view(entry.category) == cat.id) {
                ++matched;
                CHECK(entry.name != nullptr && entry.name[0] != '\0');
                CHECK(std::isfinite(entry.x) && std::isfinite(entry.y) && std::isfinite(entry.z));
                CHECK(is_within_leonida_bounds(entry.x, entry.y));
            }
        }
        CHECK(matched == cat.count);
        poi_total += matched;
    }
    CHECK(poi_total == kWorldPoiCatalog.size());

    CHECK(kScenarioCategories.size() == 10u);
    CHECK(kScenarioCatalog.size() == 742u);
    std::size_t scen_total = 0u;
    for (const auto& cat : kScenarioCategories) {
        CHECK(cat.count > 0u);
        std::size_t matched = 0u;
        for (const auto& entry : kScenarioCatalog) {
            if (std::string_view(entry.category) == cat.id) {
                ++matched;
                CHECK(entry.raw_name != nullptr && entry.raw_name[0] != '\0');
                CHECK(entry.display != nullptr && entry.display[0] != '\0');
                CHECK(entry.hash != 0u);
                CHECK(entry.hash == natives::joaat32(entry.raw_name));
            }
        }
        CHECK(matched == cat.count);
        scen_total += matched;
    }
    CHECK(scen_total == kScenarioCatalog.size());
}


void test_plugin_menu_registry() {
    using namespace vise_menu;

    // 1. C ABI vtable compatibility checks
    const vise_menu_ext_v1* ext = global_plugin_menu_ext_v1();
    CHECK(ext != nullptr);
    CHECK(vise_menu_ext_compatible(ext) == 1);
    CHECK(vise_menu_ext_compatible(nullptr) == 0);
    vise_menu_ext_v1 bad_size = *ext;
    bad_size.size = sizeof(vise_menu_ext_v1) - 1u;
    CHECK(vise_menu_ext_compatible(&bad_size) == 0);
    vise_menu_ext_v1 bad_major = *ext;
    bad_major.abi_major = VISE_MENU_EXT_ABI_MAJOR + 1;
    CHECK(vise_menu_ext_compatible(&bad_major) == 0);

    // 2. Native plugin submenu/action/toggle lifecycle, validation, and re-entrancy
    PluginMenuRegistry reg;
    vise_menu_ext_handle_t sub_h = 0u;
    CHECK(reg.register_submenu("", "Empty ID", "", &sub_h) == VISE_ERR_INVALID_ARG);
    CHECK(reg.register_submenu("!!!", "Bad ID", "", &sub_h) == VISE_ERR_INVALID_ARG);
    CHECK(reg.register_submenu("my_mod", "   ", "", &sub_h) == VISE_ERR_INVALID_ARG);
    CHECK(reg.register_submenu("my_mod", "My Mod", "Test submenu", &sub_h) == VISE_OK);
    CHECK(sub_h != 0u);

    // Non-empty invalid page_id must return VISE_ERR_INVALID_ARG, NOT silently register at root.
    vise_menu_ext_handle_t bad_item_h = 0u;
    CHECK(reg.register_action("!!!", "Bad Page Action", "", []() {}, &bad_item_h) == VISE_ERR_INVALID_ARG);
    CHECK(reg.register_toggle("///", "Bad Page Toggle", "", false, [](bool) {}, &bad_item_h) == VISE_ERR_INVALID_ARG);
    CHECK(reg.register_action("missing_page", "Missing", "", []() {}, &bad_item_h) == VISE_ERR_NOT_FOUND);
    CHECK(reg.snapshot_items("").empty());

    // Valid root item and submenu items + re-entrant callback invocation.
    int action_hits = 0;
    bool toggle_val = false;
    vise_menu_ext_handle_t root_act_h = 0u;
    vise_menu_ext_handle_t sub_act_h = 0u;
    vise_menu_ext_handle_t sub_tog_h = 0u;
    CHECK(reg.register_action("", "Root Action", "", [&]() {
        ++action_hits;
        // Re-enter registry from callback to verify no deadlock.
        CHECK(reg.submenu_count() == 1u);
    }, &root_act_h) == VISE_OK);
    CHECK(reg.register_action("my_mod", "Sub Action", "", [&]() {
        ++action_hits;
        throw std::runtime_error("swallowed");
    }, &sub_act_h) == VISE_OK);
    CHECK(reg.register_toggle("my_mod", "Sub Toggle", "", false, [&](bool v) {
        toggle_val = v;
        CHECK(reg.item_count() == 3u);
    }, &sub_tog_h) == VISE_OK);

    CHECK(reg.invoke_action(root_act_h));
    CHECK(reg.invoke_action(sub_act_h));
    CHECK(action_hits == 2);
    CHECK(reg.invoke_toggle(sub_tog_h, true));
    CHECK(toggle_val);
    CHECK(reg.set_toggle_state(sub_tog_h, false) == VISE_OK);
    CHECK(reg.set_toggle_state(sub_act_h, true) == VISE_ERR_NOT_FOUND);

    // Re-registration invalidates old handles and preserves root items.
    vise_menu_ext_handle_t replacement = 0u;
    CHECK(reg.register_submenu("my_mod", "Reloaded Mod", "", &replacement) == VISE_OK);
    CHECK(replacement != sub_h);
    CHECK(reg.unregister_submenu(sub_h) == VISE_ERR_NOT_FOUND);
    CHECK(!reg.invoke_action(sub_act_h) && !reg.invoke_toggle(sub_tog_h, true));
    CHECK(reg.snapshot_items("my_mod").empty());
    CHECK(reg.unregister_submenu(replacement) == VISE_OK);
    CHECK(reg.submenu_count() == 0u);
    CHECK(reg.item_count() == 1u);
    CHECK(reg.unregister_item(root_act_h) == VISE_OK);
    CHECK(!reg.has_any_entries());

    // 3. Luau JSON bridge sync, toggle state preservation, and command emission
    ScopedTempDir tmp("plugin_menu_reg");
    const auto menu_json = tmp.path / "custom_menu.json";
    const auto cmd_json = tmp.path / "custom_menu_cmd.json";
    reg.set_json_bridge_paths(menu_json, cmd_json);

    // Keep one native submenu to verify JSON bridge never disturbs NativePlugin entries.
    vise_menu_ext_handle_t native_h = 0u;
    CHECK(reg.register_submenu("native_mod", "Native Mod", "", &native_h) == VISE_OK);

    {
        std::ofstream ofs(menu_json, std::ios::binary | std::ios::trunc);
        ofs << R"({
            "menus": [
                {
                    "id": "luau_demo",
                    "title": "Luau Demo",
                    "items": [
                        {"id": "spawn_fx", "label": "Spawn FX", "type": "action"},
                        {"id": "turbo_mode", "label": "Turbo Mode", "type": "toggle", "value": false}
                    ]
                }
            ]
        })";
    }
    CHECK(reg.sync_json_bridge(true));
    CHECK(reg.submenu_count() == 2u);
    const auto luau_items = reg.snapshot_items("luau_demo");
    CHECK(luau_items.size() == 2u);
    CHECK(reg.invoke_toggle(luau_items[1].handle, true));
    CHECK(std::filesystem::exists(cmd_json));

    // Re-syncing preserves toggled state across reload.
    CHECK(reg.sync_json_bridge(true));
    const auto luau_items2 = reg.snapshot_items("luau_demo");
    CHECK(luau_items2.size() == 2u && luau_items2[1].toggle_state);

    // Do not report a click or change the toggle when publication failed.
    reg.set_json_bridge_paths(menu_json, tmp.path / "blocked" / "cmd.json");
    std::ofstream(tmp.path / "blocked") << "regular file";
    CHECK(!reg.invoke_action(luau_items2[0].handle));
    CHECK(!reg.invoke_toggle(luau_items2[1].handle, false));
    CHECK(reg.snapshot_items("luau_demo")[1].toggle_state);
    reg.set_json_bridge_paths(menu_json, cmd_json);
    CHECK(reg.invoke_toggle(luau_items2[1].handle, false));
    CHECK(!reg.snapshot_items("luau_demo")[1].toggle_state);

    // Removing custom_menu.json clears Luau entries while keeping NativePlugin entries.
    std::error_code ec;
    std::filesystem::remove(menu_json, ec);
    CHECK(!reg.sync_json_bridge(true));
    CHECK(reg.submenu_count() == 1u);
    CHECK(reg.find_submenu("native_mod").has_value());
    CHECK(!reg.find_submenu("luau_demo").has_value());

    // 4. C ABI trampoline round-trip on global registry (cleaned up afterward)
    global_plugin_menu_registry().clear();
    vise_menu_ext_handle_t abi_sub = 0u;
    CHECK(ext->register_submenu("abi_test", "ABI Test", "desc", &abi_sub) == VISE_OK);
    CHECK(ext->register_action("!!!", "Bad", "", [](void*) {}, nullptr, &bad_item_h) == VISE_ERR_INVALID_ARG);
    CHECK(ext->unregister_submenu(abi_sub) == VISE_OK);
    global_plugin_menu_registry().clear();
}

void test_hardening_regressions() {
    using namespace vise_menu;

    // 1. LoadoutPresetStore: extreme finite floats (FLT_MAX) must clamp and never truncate num_buf.
    {
        LoadoutPreset p{};
        p.name = "MaxFloat";
        p.vehicle_model = "adder";
        p.paint_primary_mod_hash = 0xFFFFFFFFu;
        p.paint_secondary_mod_hash = 0xFFFFFFFFu;
        p.primary_weapon_hash = 0xFFFFFFFFu;
        p.fast_run_mult = 3.0f;
        p.has_position = true;
        p.pos_x = std::numeric_limits<float>::max();
        p.pos_y = std::numeric_limits<float>::lowest();
        p.pos_z = std::numeric_limits<float>::max();
        p.heading_rad = std::numeric_limits<float>::max();

        LoadoutPresetStore store;
        const auto stored = store.upsert(p);
        CHECK(stored.pos_x == 50000.0f && stored.pos_y == -50000.0f && stored.pos_z == 50000.0f);
        CHECK(std::isfinite(stored.heading_rad) && std::fabs(stored.heading_rad) < 6.3f);

        const std::string json = store.serialize_json();
        LoadoutPresetStore reloaded;
        CHECK(reloaded.parse_json(json));
        CHECK(reloaded.size() == 1u);
        CHECK(reloaded.presets()[0].has_position);
        CHECK(reloaded.presets()[0].pos_x == 50000.0f);
        CHECK(reloaded.presets()[0].pos_y == -50000.0f);
        CHECK(reloaded.presets()[0].pos_z == 50000.0f);
    }

    // 2. MenuSettingsStore: extreme finite bookmark coords must clamp and never truncate coord_buf.
    {
        MenuSettingsStore store;
        const auto bm = store.add_bookmark(
            std::numeric_limits<float>::max(),
            std::numeric_limits<float>::lowest(),
            std::numeric_limits<float>::max(),
            std::numeric_limits<float>::lowest(),
            "Extreme");
        CHECK(bm.has_value());
        CHECK(bm->x == 50000.0f && bm->y == -50000.0f && bm->z == 50000.0f);
        CHECK(std::isfinite(bm->heading_rad) && std::fabs(bm->heading_rad) < 6.3f);

        MenuProfileData parsed{};
        CHECK(MenuSettingsStore::parse_json(store.serialize_json(), parsed));
        CHECK(parsed.bookmarks.size() == 1u);
        CHECK(parsed.bookmarks[0].x == 50000.0f);
        CHECK(parsed.bookmarks[0].y == -50000.0f);
        CHECK(parsed.bookmarks[0].z == 50000.0f);
    }

    // 3. JSON number & bool parsers reject trailing garbage, hex literals, and leading '+'.
    {
        double num = 0.0;
        CHECK(!menu_settings_detail::find_json_number("{\"x\": 123abc}", "x", num));
        CHECK(!menu_settings_detail::find_json_number("{\"x\": 0x10}", "x", num));
        CHECK(!menu_settings_detail::find_json_number("{\"x\": -0X10}", "x", num));
        CHECK(!menu_settings_detail::find_json_number("{\"x\": +5}", "x", num));
        CHECK(menu_settings_detail::find_json_number("{\"x\": -12.5}", "x", num) && num == -12.5);

        bool bval = false;
        CHECK(!menu_settings_detail::find_json_bool("{\"g\": true_garbage}", "g", bval));
        CHECK(!menu_settings_detail::find_json_bool("{\"g\": falsehood}", "g", bval));
        CHECK(menu_settings_detail::find_json_bool("{\"g\": true}", "g", bval) && bval);
        CHECK(menu_settings_detail::find_json_bool("{\"g\": false}", "g", bval) && !bval);
    }

    // 4. SavedLocationStore::add_auto_named with 80-char zone_name preserves unique #N suffixes.
    {
        SavedLocationStore store;
        const std::string long_zone(80u, 'Z');
        const auto l1 = store.add_auto_named(1.0f, 2.0f, 3.0f, 0.0f, long_zone);
        const auto l2 = store.add_auto_named(4.0f, 5.0f, 6.0f, 0.0f, long_zone);
        const auto l3 = store.add_auto_named(7.0f, 8.0f, 9.0f, 0.0f, long_zone);
        CHECK(l1.has_value() && l2.has_value() && l3.has_value());
        CHECK(l1->name.size() <= 80u && l2->name.size() <= 80u && l3->name.size() <= 80u);
        CHECK(l1->name != l2->name && l2->name != l3->name && l1->name != l3->name);
        CHECK(l1->name.ends_with(" #1") && l2->name.ends_with(" #2") && l3->name.ends_with(" #3"));
    }

    // 5. VehicleFavoritesStore::parse_json deduplicates case-insensitive preset names & caps text length.
    {
        VehicleFavoritesStore store;
        const char* dup_json =
            "{\"presets\":["
            "{\"name\":\"Drift\",\"model\":\"banshee\",\"top_speed_mult\":2.0},"
            "{\"name\":\"drift\",\"model\":\"sultan\",\"top_speed_mult\":4.0}"
            "]}";
        CHECK(store.parse_json(dup_json));
        CHECK(store.presets().size() == 1u);
        CHECK(store.presets()[0].model == "sultan");
        CHECK(store.presets()[0].top_speed_mult == 4.0f);

        const std::string huge(500u, 'A');
        CHECK(detail::sanitize_text(huge).size() == 80u);
    }

    // 6. wardrobe_logic::build_live_dress_piece_list places uncategorized target_item_hash LAST.
    {
        struct FakeInv { uint32_t item_hash; bool worn; };
        const std::vector<FakeInv> inv = {
            {0x11111111u, true}, // uncategorized target already worn in inventory
            {0x22222222u, true}, // another uncategorized worn item
        };
        std::vector<uint32_t> session;
        const auto pieces = wardrobe_logic::build_live_dress_piece_list(
            inv, session, 0x11111111u, true,
            [](uint32_t) -> std::optional<uint16_t> { return std::nullopt; });
        CHECK(pieces.size() == 2u);
        CHECK(pieces[0] == 0x22222222u);
        CHECK(pieces[1] == 0x11111111u);
    }

    // 7. FirstPersonController handles NaN/Inf timestamps without poisoning timers.
    {
        struct MockFp {
            std::uintptr_t base = 0x140000000u;
            std::uintptr_t comp = 0x200000000u;
            std::int32_t mode = scarlett::kFpModeThird;
            std::int32_t req = scarlett::kFpReqNone;
            bool hooked = false;
        } mock{};

        scarlett::FirstPersonControllerOps ops{};
        ops.ctx = &mock;
        ops.verify_binary = [](void* ctx, std::uintptr_t* out_base, const char**) noexcept {
            *out_base = static_cast<MockFp*>(ctx)->base;
            return true;
        };
        ops.arm_hook = [](void* ctx, const char**) noexcept {
            static_cast<MockFp*>(ctx)->hooked = true;
            return true;
        };
        ops.disarm_hook = [](void* ctx) noexcept {
            static_cast<MockFp*>(ctx)->hooked = false;
            return true;
        };
        ops.read_captured_component = [](void* ctx) noexcept {
            return static_cast<MockFp*>(ctx)->comp;
        };
        ops.read_u64 = [](void* ctx, std::uintptr_t addr, std::uint64_t& out) noexcept {
            auto* m = static_cast<MockFp*>(ctx);
            if (addr != m->comp) return false;
            out = static_cast<std::uint64_t>(m->base + scarlett::kFpVtableRva);
            return true;
        };
        ops.read_i32 = [](void* ctx, std::uintptr_t addr, std::int32_t& out) noexcept {
            auto* m = static_cast<MockFp*>(ctx);
            if (addr == m->comp + scarlett::kFpModeOff) { out = m->mode; return true; }
            if (addr == m->comp + scarlett::kFpRequestOff) { out = m->req; return true; }
            return false;
        };
        ops.write_i32 = [](void* ctx, std::uintptr_t addr, std::int32_t val) noexcept {
            auto* m = static_cast<MockFp*>(ctx);
            if (addr == m->comp + scarlett::kFpRequestOff) { m->req = val; return true; }
            return false;
        };

        scarlett::FirstPersonController fp{};
        const double nan = std::numeric_limits<double>::quiet_NaN();
        fp.tick(true, false, nan, ops); // arms hook
        fp.tick(true, false, nan, ops); // captures component & applies FP without poisoning next_verify
        CHECK(fp.applied);
        CHECK(std::isfinite(fp.next_verify));
        mock.mode = scarlett::kFpModeFirst;
        fp.tick(false, false, nan, ops); // disables FP with NaN timestamp; completes restore immediately
        CHECK(!fp.applied && !fp.restoring);
        CHECK(mock.req == scarlett::kFpReqNone);
        CHECK(std::isfinite(fp.restore_by));
    }

    // 8. RepeatButtonState::poll near INT64_MAX does not overflow.
    {
        RepeatButtonState btn{};
        const std::int64_t near_max = std::numeric_limits<std::int64_t>::max() - 10;
        CHECK(btn.poll(true, near_max, true));
        CHECK(btn.next_repeat_ms == std::numeric_limits<std::int64_t>::max());
        CHECK(!btn.poll(true, near_max + 5, true));
        CHECK(btn.poll(true, std::numeric_limits<std::int64_t>::max(), true));
        CHECK(btn.next_repeat_ms == std::numeric_limits<std::int64_t>::max());
    }
}

struct MenuExtCalls {
    int32_t last_int = -1;
    float last_float = -1.0f;
    int calls = 0;
};

void VISE_CALL menu_ext_on_int(void* user, int32_t value) {
    auto* c = static_cast<MenuExtCalls*>(user);
    c->last_int = value;
    ++c->calls;
}

void VISE_CALL menu_ext_on_float(void* user, float value) {
    auto* c = static_cast<MenuExtCalls*>(user);
    c->last_float = value;
    ++c->calls;
}

// Menu extension ABI 1.2: number, list and heading rows.
void test_plugin_menu_value_items() {
    using namespace vise_menu;

    const vise_menu_ext_v1* ext = global_plugin_menu_ext_v1();
    auto& reg = global_plugin_menu_registry();
    CHECK(ext->abi_minor >= 2);
    CHECK(offsetof(vise_menu_ext_v1, register_int) ==
          offsetof(vise_menu_ext_v1, is_menu_open) + sizeof(void*));
    CHECK(ext->size == sizeof(vise_menu_ext_v1));

    vise_menu_ext_handle_t page = 0, number = 0, real = 0, list = 0, header = 0, bad = 99;
    CHECK(ext->register_submenu("values", "Values", "", &page) == VISE_OK);

    MenuExtCalls calls{};
    CHECK(ext->register_int("values", "Count", "", 50, 0, 10, 2, menu_ext_on_int, &calls, &number) == VISE_OK);
    CHECK(ext->register_float("values", "Speed", "", 1.5f, 0.0f, 4.0f, 0.25f, menu_ext_on_float, &calls, &real) == VISE_OK);
    const char* const options[] = {"Slow", "Fast", "Absurd"};
    CHECK(ext->register_list("values", "Mode", "", options, 3, -4, menu_ext_on_int, &calls, &list) == VISE_OK);
    CHECK(ext->register_header("values", "Advanced", &header) == VISE_OK);
    CHECK(number != 0 && real != 0 && list != 0 && header != 0);

    auto items = reg.snapshot_items("values");
    CHECK(items.size() == 4u);
    if (items.size() == 4u) {
        CHECK(items[0].kind == ExtItemKind::Int && items[0].int_value == 10); // clamped
        CHECK(items[1].kind == ExtItemKind::Float && items[1].float_value == 1.5f);
        CHECK(items[2].kind == ExtItemKind::List && items[2].int_value == 0);
        CHECK(items[2].options.size() == 3u && items[2].options[2] == "Absurd");
        CHECK(items[3].kind == ExtItemKind::Header && items[3].label == "Advanced");
    }

    // Setters clamp and do not call back.
    CHECK(ext->set_int(number, -5) == VISE_OK);
    CHECK(ext->set_float(real, 100.0f) == VISE_OK);
    CHECK(ext->set_list_index(list, 7) == VISE_OK);
    CHECK(ext->set_float(real, std::numeric_limits<float>::quiet_NaN()) == VISE_ERR_INVALID_ARG);
    CHECK(calls.calls == 0);
    items = reg.snapshot_items("values");
    if (items.size() == 4u) {
        CHECK(items[0].int_value == 0);
        CHECK(items[1].float_value == 4.0f);
        CHECK(items[2].int_value == 2);
    }

    // A setter only takes its own kind of row.
    CHECK(ext->set_int(list, 1) == VISE_ERR_NOT_FOUND);
    CHECK(ext->set_float(number, 1.0f) == VISE_ERR_NOT_FOUND);
    CHECK(ext->set_list_index(header, 0) == VISE_ERR_NOT_FOUND);
    CHECK(ext->set_int(0, 1) == VISE_ERR_INVALID_ARG);

    // notify reaches the plugin and leaves the stored value alone.
    CHECK(reg.notify_int(number, 4));
    CHECK(calls.last_int == 4 && calls.calls == 1);
    CHECK(reg.notify_int(list, 1));
    CHECK(calls.last_int == 1);
    CHECK(reg.notify_float(real, 2.25f));
    CHECK(calls.last_float == 2.25f);
    CHECK(!reg.notify_int(real, 1) && !reg.notify_float(number, 1.0f));
    items = reg.snapshot_items("values");
    CHECK(items.size() == 4u && items[0].int_value == 0);

    // Refused arguments leave the handle at 0 and add nothing.
    const char* const holes[] = {"One", nullptr};
    const char* const blank[] = {"One", "   "};
    CHECK(ext->register_int("values", "R", "", 0, 5, 1, 1, menu_ext_on_int, &calls, &bad) == VISE_ERR_INVALID_ARG);
    CHECK(bad == 0);
    CHECK(ext->register_int("values", "S", "", 0, 0, 1, 0, menu_ext_on_int, &calls, &bad) == VISE_ERR_INVALID_ARG);
    CHECK(ext->register_int("values", "F", "", 0, 0, 1, 1, nullptr, &calls, &bad) == VISE_ERR_INVALID_ARG);
    CHECK(ext->register_float("values", "I", "", 0.0f, 0.0f, std::numeric_limits<float>::infinity(), 1.0f,
                              menu_ext_on_float, &calls, &bad) == VISE_ERR_INVALID_ARG);
    CHECK(ext->register_list("values", "N", "", options, 0, 0, menu_ext_on_int, &calls, &bad) == VISE_ERR_INVALID_ARG);
    CHECK(ext->register_list("values", "M", "", options, 65, 0, menu_ext_on_int, &calls, &bad) == VISE_ERR_INVALID_ARG);
    CHECK(ext->register_list("values", "H", "", holes, 2, 0, menu_ext_on_int, &calls, &bad) == VISE_ERR_INVALID_ARG);
    CHECK(ext->register_list("values", "B", "", blank, 2, 0, menu_ext_on_int, &calls, &bad) == VISE_ERR_INVALID_ARG);
    CHECK(ext->register_header("values", "", &bad) == VISE_ERR_INVALID_ARG);
    CHECK(ext->register_header("nowhere", "X", &bad) == VISE_ERR_NOT_FOUND);
    // A page id that sanitizes to nothing is rejected, not placed on the root page.
    const size_t root_rows = reg.snapshot_items("").size();
    CHECK(ext->register_header("!!!", "X", &bad) == VISE_ERR_INVALID_ARG);
    CHECK(ext->register_info("!!!", "X", "v", &bad) == VISE_ERR_INVALID_ARG);
    CHECK(reg.snapshot_items("").size() == root_rows);
    CHECK(reg.snapshot_items("values").size() == 4u);

    CHECK(ext->unregister_item(header) == VISE_OK);
    CHECK(ext->unregister_submenu(page) == VISE_OK);
    CHECK(reg.item_count() == 0u);
    CHECK(ext->set_int(number, 1) == VISE_ERR_NOT_FOUND);
    reg.clear();
}

// Menu extension ABI 1.2: info rows and changing a row later.
void test_plugin_menu_item_updates() {
    using namespace vise_menu;

    const vise_menu_ext_v1* ext = global_plugin_menu_ext_v1();
    auto& reg = global_plugin_menu_registry();
    CHECK(offsetof(vise_menu_ext_v1, register_info) ==
          offsetof(vise_menu_ext_v1, set_list_index) + sizeof(void*));
    CHECK(ext->size == sizeof(vise_menu_ext_v1));

    vise_menu_ext_handle_t page = 0, info = 0, act = 0, num = 0, bad = 99;
    CHECK(ext->register_submenu("updates", "Updates", "", &page) == VISE_OK);
    CHECK(ext->register_info("updates", "Status", "Idle", &info) == VISE_OK);
    CHECK(ext->register_info("updates", "", "x", &bad) == VISE_ERR_INVALID_ARG);
    CHECK(bad == 0);
    CHECK(ext->register_info("nowhere", "S", "x", &bad) == VISE_ERR_NOT_FOUND);
    CHECK(ext->register_info("updates", "S", nullptr, nullptr) == VISE_ERR_INVALID_ARG);
    MenuExtCalls calls{};
    CHECK(ext->register_int("updates", "Count", "", 1, 0, 9, 1, menu_ext_on_int, &calls, &num) == VISE_OK);
    CHECK(reg.register_action("updates", "Go", "", []() {}, &act) == VISE_OK);

    auto items = reg.snapshot_items("updates");
    CHECK(items.size() == 3u);
    if (items.size() == 3u) {
        CHECK(items[0].kind == ExtItemKind::Info && items[0].info_text == "Idle");
    }

    // Info text: control characters are dropped and the text is cut at 120 bytes.
    CHECK(ext->set_info_text(info, "Running\n 3/5") == VISE_OK);
    items = reg.snapshot_items("updates");
    CHECK(!items.empty() && items[0].info_text == "Running 3/5");
    CHECK(ext->set_info_text(info, std::string(300, 'x').c_str()) == VISE_OK);
    CHECK(reg.snapshot_items("updates")[0].info_text.size() == kMaxExtInfoText);
    CHECK(ext->set_info_text(info, nullptr) == VISE_OK);
    CHECK(reg.snapshot_items("updates")[0].info_text.empty());
    CHECK(ext->set_info_text(num, "x") == VISE_ERR_NOT_FOUND);
    CHECK(ext->set_info_text(0, "x") == VISE_ERR_INVALID_ARG);

    // Label and description work on every kind of row.
    CHECK(ext->set_label(num, "Total") == VISE_OK);
    CHECK(ext->set_description(num, "How many") == VISE_OK);
    CHECK(ext->set_label(info, "Progress") == VISE_OK);
    items = reg.snapshot_items("updates");
    CHECK(items.size() == 3u && items[0].label == "Progress");
    CHECK(items.size() == 3u && items[1].label == "Total" && items[1].description == "How many");
    CHECK(items.size() == 3u && items[1].command_id == "Count"); // the id does not follow the label
    CHECK(ext->set_label(num, "   ") == VISE_ERR_INVALID_ARG);
    CHECK(ext->set_label(num, nullptr) == VISE_ERR_INVALID_ARG);
    CHECK(ext->set_label(0, "x") == VISE_ERR_INVALID_ARG);
    CHECK(ext->set_label(424242, "x") == VISE_ERR_NOT_FOUND);
    CHECK(ext->set_description(num, nullptr) == VISE_OK);
    CHECK(reg.snapshot_items("updates")[1].description.empty());

    // A hidden row leaves the page but keeps its value and handle.
    CHECK(ext->set_int(num, 7) == VISE_OK);
    CHECK(ext->set_visible(num, 0) == VISE_OK);
    items = reg.snapshot_items("updates");
    CHECK(items.size() == 2u);
    CHECK(reg.item_count() == 3u);
    CHECK(ext->set_int(num, 8) == VISE_OK); // still reachable
    CHECK(ext->set_visible(num, 5) == VISE_OK);
    items = reg.snapshot_items("updates");
    CHECK(items.size() == 3u && items[1].int_value == 8);
    CHECK(ext->set_visible(0, 1) == VISE_ERR_INVALID_ARG);
    CHECK(ext->set_visible(424242, 1) == VISE_ERR_NOT_FOUND);

    CHECK(ext->unregister_submenu(page) == VISE_OK);
    CHECK(ext->set_visible(info, 1) == VISE_ERR_NOT_FOUND);
    CHECK(ext->set_info_text(info, "x") == VISE_ERR_NOT_FOUND);
    reg.clear();
}

void test_plugin_menu_json_bridge_hardening() {
    using namespace vise_menu;

    // 1. Oversized (>256 KiB), directory (non-regular), and symlink rejection in sync_json_bridge().
    {
        ScopedTempDir tmp("plugin_menu_bridge_hardening");
        const auto menu_json = tmp.path / "custom_menu.json";
        const auto cmd_json = tmp.path / "custom_menu_cmd.json";

        PluginMenuRegistry reg;
        reg.set_json_bridge_paths(menu_json, cmd_json);

        // 1a. Oversized file (> kMaxCustomMenuJsonBytes) is rejected.
        {
            const std::string prefix = R"({"menus":[{"id":"big","title":"Big","items":[]}]})";
            std::string oversized = prefix;
            oversized.append(static_cast<std::size_t>(kMaxCustomMenuJsonBytes) + 1u - prefix.size(), ' ');
            CHECK(oversized.size() == static_cast<std::size_t>(kMaxCustomMenuJsonBytes) + 1u);
            std::ofstream ofs(menu_json, std::ios::binary | std::ios::trunc);
            ofs.write(oversized.data(), static_cast<std::streamsize>(oversized.size()));
        }
        CHECK(!reg.sync_json_bridge(true));
        CHECK(reg.submenu_count() == 0u);

        // 1b. Non-regular file (directory at menu_json path) is rejected.
        {
            const auto dir_as_file = tmp.path / "menu_dir.json";
            std::error_code ec;
            std::filesystem::create_directory(dir_as_file, ec);
            CHECK(!ec);
            reg.set_json_bridge_paths(dir_as_file, cmd_json);
            CHECK(!reg.sync_json_bridge(true));
            CHECK(reg.submenu_count() == 0u);
        }

        // 1c. Symlink at menu_json path is rejected.
        {
            const auto real_file = tmp.path / "real_menu.json";
            {
                std::ofstream ofs(real_file, std::ios::binary | std::ios::trunc);
                ofs << R"({"menus":[{"id":"real","title":"Real","items":[]}]})";
            }
            const auto link_file = tmp.path / "link_menu.json";
            std::error_code ec;
            std::filesystem::create_symlink(real_file, link_file, ec);
#ifndef _WIN32
            CHECK(!ec);
#endif
            if (!ec) {
                reg.set_json_bridge_paths(link_file, cmd_json);
                CHECK(!reg.sync_json_bridge(true));
                CHECK(reg.submenu_count() == 0u);
            }
        }
    }

    // 2. String-aware array/object scanning with braces, brackets, and escaped quotes in strings.
    {
        const std::string tricky_json = R"({
            "menus": [
                "ignore {not_an_object} [v0] \"quoted\"",
                [{"id": "nested_skip", "title": "Nested Skip"}],
                {
                    "id": "tricky_mod",
                    "title": "Spawn {Car} [v2] \"GT\"",
                    "description": "Menu {desc} with [brackets] and \"quotes\"",
                    "items": [
                        "skip {fake_item} \"quoted\"",
                        [{"label": "nested_item_skip"}],
                        {
                            "id": "boost_gt",
                            "label": "Boost {Nitro} [x2] \"Max\"",
                            "description": "Use {key} [F5] \"now\"",
                            "type": "action"
                        },
                        {
                            "id": "drift_tog",
                            "label": "Drift [Pro] \"Mode\"",
                            "type": "toggle",
                            "value": true
                        }
                    ]
                }
            ]
        })";

        std::vector<PluginMenuRegistry::ParsedJsonMenu> parsed;
        CHECK(PluginMenuRegistry::parse_custom_menu_json(tricky_json, parsed));
        CHECK(parsed.size() == 1u);
        if (parsed.size() == 1u) {
            CHECK(parsed[0].id == "tricky_mod");
            CHECK(parsed[0].title == "Spawn {Car} [v2] \"GT\"");
            CHECK(parsed[0].description == "Menu {desc} with [brackets] and \"quotes\"");
            CHECK(parsed[0].items.size() == 2u);
            if (parsed[0].items.size() == 2u) {
                CHECK(parsed[0].items[0].id == "boost_gt");
                CHECK(parsed[0].items[0].label == "Boost {Nitro} [x2] \"Max\"");
                CHECK(parsed[0].items[0].description == "Use {key} [F5] \"now\"");
                CHECK(parsed[0].items[0].kind == ExtItemKind::Action);
                CHECK(parsed[0].items[1].id == "drift_tog");
                CHECK(parsed[0].items[1].label == "Drift [Pro] \"Mode\"");
                CHECK(parsed[0].items[1].kind == ExtItemKind::Toggle);
                CHECK(parsed[0].items[1].initial_value);
            }
        }

        // Malformed arrays (unterminated string, unclosed object) must fail cleanly.
        std::vector<PluginMenuRegistry::ParsedJsonMenu> bad;
        CHECK(!PluginMenuRegistry::parse_custom_menu_json(
            R"({"menus": ["unterminated {string]})", bad));
        CHECK(!PluginMenuRegistry::parse_custom_menu_json(
            R"({"menus": [{"id":"a","title":"A","items":[{"label":"B"}]}]})" + std::string("x"), bad));
        CHECK(!PluginMenuRegistry::parse_custom_menu_json(
            R"({"menus": [{"id":"a","title":"A","items":[{"label":"unclosed"}}]})", bad));
    }

    // 3. Menu without "description" must NOT steal nested item or nested object "description".
    {
        const std::string no_menu_desc_json = R"({
            "menus": [
                {
                    "id": "no_desc_menu",
                    "title": "No Desc Menu",
                    "meta": {"description": "Nested meta description"},
                    "items": [
                        {
                            "id": "first_item",
                            "label": "First Item",
                            "description": "Item only description",
                            "type": "action"
                        }
                    ]
                }
            ]
        })";

        std::vector<PluginMenuRegistry::ParsedJsonMenu> parsed;
        CHECK(PluginMenuRegistry::parse_custom_menu_json(no_menu_desc_json, parsed));
        CHECK(parsed.size() == 1u);
        if (parsed.size() == 1u) {
            CHECK(parsed[0].id == "no_desc_menu");
            CHECK(parsed[0].description.empty());
            CHECK(parsed[0].items.size() == 1u);
            if (parsed[0].items.size() == 1u) {
                CHECK(parsed[0].items[0].description == "Item only description");
            }
        }

        ScopedTempDir tmp("plugin_menu_no_desc");
        const auto menu_json = tmp.path / "custom_menu.json";
        const auto cmd_json = tmp.path / "custom_menu_cmd.json";
        {
            std::ofstream ofs(menu_json, std::ios::binary | std::ios::trunc);
            ofs << no_menu_desc_json;
        }
        PluginMenuRegistry reg;
        reg.set_json_bridge_paths(menu_json, cmd_json);
        CHECK(reg.sync_json_bridge(true));
        const auto sub = reg.find_submenu("no_desc_menu");
        CHECK(sub.has_value());
        if (sub.has_value()) {
            CHECK(sub->description != "Item only description");
            CHECK(sub->description != "Nested meta description");
        }
        const auto items = reg.snapshot_items("no_desc_menu");
        CHECK(items.size() == 1u && items[0].description == "Item only description");
    }

    // 4. Concurrent invoke_action() / invoke_toggle() serialize seq monotonically and atomically.
    {
        ScopedTempDir tmp("plugin_menu_concurrent_cmd");
        const auto menu_json = tmp.path / "custom_menu.json";
        const auto cmd_json = tmp.path / "custom_menu_cmd.json";
        {
            std::ofstream ofs(menu_json, std::ios::binary | std::ios::trunc);
            ofs << R"({
                "menus": [
                    {
                        "id": "conc_demo",
                        "title": "Concurrency Demo",
                        "items": [
                            {"id": "act_one", "label": "Action One", "type": "action"},
                            {"id": "tog_one", "label": "Toggle One", "type": "toggle", "value": false}
                        ]
                    }
                ]
            })";
        }

        PluginMenuRegistry reg;
        reg.set_json_bridge_paths(menu_json, cmd_json);
        CHECK(reg.sync_json_bridge(true));
        const auto items = reg.snapshot_items("conc_demo");
        CHECK(items.size() == 2u);
        if (items.size() == 2u) {
            const vise_menu_ext_handle_t act_h = items[0].handle;
            const vise_menu_ext_handle_t tog_h = items[1].handle;

            constexpr int kThreads = 4;
            constexpr int kItersPerThread = 25;
            constexpr int kExpectedTotalSeq = kThreads * kItersPerThread * 2;

            std::atomic<bool> done{false};
            std::atomic<bool> reader_ok{true};
            std::atomic<int> invoke_failures{0};

            auto trim_ws = [](std::string_view sv) -> std::string_view {
                while (!sv.empty() && std::isspace(static_cast<unsigned char>(sv.front()))) {
                    sv.remove_prefix(1u);
                }
                while (!sv.empty() && std::isspace(static_cast<unsigned char>(sv.back()))) {
                    sv.remove_suffix(1u);
                }
                return sv;
            };

            auto read_file_shared = [](const std::filesystem::path& p, std::string& out) -> bool {
                out.clear();
#ifdef _WIN32
                HANDLE h = ::CreateFileW(
                    p.c_str(),
                    GENERIC_READ,
                    FILE_SHARE_READ | FILE_SHARE_WRITE | FILE_SHARE_DELETE,
                    nullptr,
                    OPEN_EXISTING,
                    FILE_ATTRIBUTE_NORMAL,
                    nullptr);
                if (h == INVALID_HANDLE_VALUE) {
                    return false;
                }
                char buf[4096];
                DWORD got = 0u;
                while (::ReadFile(h, buf, static_cast<DWORD>(sizeof(buf)), &got, nullptr) != 0 && got > 0u) {
                    out.append(buf, static_cast<std::size_t>(got));
                }
                ::CloseHandle(h);
                return !out.empty();
#else
                std::ifstream ifs(p, std::ios::binary);
                if (!ifs) {
                    return false;
                }
                out.assign((std::istreambuf_iterator<char>(ifs)), std::istreambuf_iterator<char>());
                return !out.empty();
#endif
            };

            std::thread reader([&]() {
                double last_seq = 0.0;
                std::string content;
                while (!done.load(std::memory_order_acquire)) {
                    if (!read_file_shared(cmd_json, content)) {
                        std::this_thread::yield();
                        continue;
                    }
                    const std::string_view trimmed = trim_ws(content);
                    if (trimmed.empty()) {
                        continue;
                    }
                    double seq = 0.0;
                    std::string menu_id;
                    if (!menu_settings_detail::find_json_number(trimmed, "seq", seq) ||
                        !menu_settings_detail::find_json_string(trimmed, "menu_id", menu_id) ||
                        menu_id != "conc_demo" ||
                        seq < last_seq) {
                        reader_ok.store(false, std::memory_order_release);
                        break;
                    }
                    last_seq = seq;
                    std::this_thread::yield();
                }
            });

            std::vector<std::thread> workers;
            workers.reserve(static_cast<std::size_t>(kThreads));
            for (int t = 0; t < kThreads; ++t) {
                workers.emplace_back([&, t]() {
                    for (int i = 0; i < kItersPerThread; ++i) {
                        if (!reg.invoke_action(act_h)) {
                            invoke_failures.fetch_add(1, std::memory_order_relaxed);
                        }
                        if (!reg.invoke_toggle(tog_h, ((t + i) % 2) == 0)) {
                            invoke_failures.fetch_add(1, std::memory_order_relaxed);
                        }
                    }
                });
            }
            for (auto& w : workers) {
                w.join();
            }
            done.store(true, std::memory_order_release);
            reader.join();

            CHECK(invoke_failures.load() == 0);
            CHECK(reader_ok.load());

            std::ifstream ifs(cmd_json, std::ios::binary);
            CHECK(static_cast<bool>(ifs));
            const std::string final_content((std::istreambuf_iterator<char>(ifs)),
                                            std::istreambuf_iterator<char>());
            const std::string_view final_trimmed = trim_ws(final_content);
            double final_seq = 0.0;
            std::string final_menu_id;
            CHECK(menu_settings_detail::find_json_number(final_trimmed, "seq", final_seq));
            CHECK(menu_settings_detail::find_json_string(final_trimmed, "menu_id", final_menu_id));
            CHECK(final_menu_id == "conc_demo");
            CHECK(static_cast<int>(final_seq) == kExpectedTotalSeq);

            // Ensure no stray temp files were left behind after concurrent atomic writes.
            std::error_code ec;
            std::size_t leftover_tmps = 0u;
            for (const auto& entry : std::filesystem::directory_iterator(tmp.path, ec)) {
                const auto name = entry.path().filename().string();
                if (name.find(".tmp") != std::string::npos) {
                    ++leftover_tmps;
                }
            }
            CHECK(!ec && leftover_tmps == 0u);
        }
    }
}

} // namespace

void test_float_step_decimals() {
    CHECK(vise_menu::float_step_decimals(1.0f) == 0);
    CHECK(vise_menu::float_step_decimals(0.5f) == 1);
    CHECK(vise_menu::float_step_decimals(0.25f) == 2);
    CHECK(vise_menu::float_step_decimals(0.01f) == 2);
    CHECK(vise_menu::float_step_decimals(0.001f) == 3);
    // Steps below 0.001 still show every step: a 0.0001 step reads 0.0000, 0.0001, 0.0002.
    CHECK(vise_menu::float_step_decimals(0.0001f) == 4);
    CHECK(vise_menu::float_step_decimals(0.00005f) == 5);
    CHECK(vise_menu::float_step_decimals(0.000025f) == 6);
    CHECK(vise_menu::float_step_decimals(0.000001f) == 6);
    CHECK(vise_menu::float_step_decimals(0.0000001f) == 6);
    CHECK(std::string(vise_menu::float_step_format(4)) == "%.4f");
    CHECK(std::string(vise_menu::float_step_format(-1)) == "%.0f");
    CHECK(std::string(vise_menu::float_step_format(99)) == "%.6f");
}

int main() {
    test_float_step_decimals();
    test_input_nav();
    test_menu_settings();
    test_cash_adjustments();
    test_fast_run_reset_settings();
    test_vehicle_favorites();
    test_luau_script_manager();
    test_leonida_landmarks();
    test_vehicle_catalog();
    test_explosion_catalog();
    test_clock_pause_route();
    test_ped_lock_key_packing();
    test_first_person_controller();
    test_loadout_presets();
    test_saved_locations();
    test_object_ped_catalog();
    test_wardrobe_and_ped_catalog_data();
    test_wardrobe_logic();
    test_carry_smoothing_and_sanitization();
    test_replaced_ped_action();
    test_script_task_token_cache();
    test_fuzzer_ub_and_control_char_regressions();
    test_world_poi_and_scenario_catalogs_portable();
    test_plugin_menu_registry();
    test_plugin_menu_value_items();
    test_plugin_menu_item_updates();
    test_hardening_regressions();
    test_plugin_menu_json_bridge_hardening();

    if (g_failures != 0) {
        std::fprintf(stderr, "vise_menu_portable_tests: %d failure(s)\n", g_failures);
        return EXIT_FAILURE;
    }
    std::printf("vise_menu_portable_tests: PASS (25/25 suites)\n");
    return EXIT_SUCCESS;
}
