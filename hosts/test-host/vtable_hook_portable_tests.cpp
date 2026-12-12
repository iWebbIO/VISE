#include <vise/vtable_hook.hpp>

#include <array>
#include <cstdint>
#include <cstdio>
#include <utility>

namespace {

using vise::core::VtableHookPair;
using vise::core::VtableSlotHook;
using vise::core::VtableSlotProtectOps;
using vise::core::VtableSlotUninstallResult;
using vise::core::VtableUninstallStatus;

int fail(const char* message)
{
    std::fprintf(stderr, "VISE portable vtable hook tests: %s\n", message);
    return 1;
}

struct FakeObject {
    void** vtable = nullptr;
};

using ComputeFn = int (*)(FakeObject*, int);

int g_orig_calls = 0;
int g_vise_detour_calls = 0;
int g_third_party_calls = 0;
bool g_vise_active = false;
ComputeFn g_vise_next = nullptr;
ComputeFn g_third_party_next = nullptr;

int fake_original(FakeObject*, int value)
{
    ++g_orig_calls;
    return value + 10;
}

int fake_vise_detour(FakeObject* self, int value)
{
    ++g_vise_detour_calls;
    const int bonus = g_vise_active ? 100 : 0;
    return g_vise_next(self, value) + bonus;
}

int fake_third_party_detour(FakeObject* self, int value)
{
    ++g_third_party_calls;
    return g_third_party_next(self, value) + 1000;
}

int fake_original_secondary(FakeObject*, int value)
{
    return value * 2;
}

int fake_vise_secondary_detour(FakeObject*, int value)
{
    return value * 3;
}

int invoke_slot(FakeObject* obj, std::size_t slot, int value)
{
    auto fn = reinterpret_cast<ComputeFn>(obj->vtable[slot]);
    return fn(obj, value);
}

int test_null_and_invalid_inputs()
{
    std::array<void*, 4> vtable{};
    vtable[0] = reinterpret_cast<void*>(&fake_original);
    FakeObject obj{vtable.data()};
    FakeObject null_vtable_obj{nullptr};

    VtableSlotHook hook;
    if (hook.installed() || hook.original() != nullptr || hook.detour() != nullptr)
        return fail("new VtableSlotHook should start uninstalled");

    // Uninstall on never-installed hook is a safe no-op.
    const VtableSlotUninstallResult idle_res = hook.uninstall();
    if (idle_res.status != VtableUninstallStatus::not_installed)
        return fail("uninstall on idle hook did not return not_installed");

    void* orig = reinterpret_cast<void*>(static_cast<std::uintptr_t>(0x1u));
    if (hook.install(nullptr, 0u, reinterpret_cast<void*>(&fake_vise_detour), &orig) ||
        orig != nullptr || hook.installed()) {
        return fail("install accepted null object");
    }

    orig = reinterpret_cast<void*>(static_cast<std::uintptr_t>(0x1u));
    if (hook.install(&obj, 0u, nullptr, &orig) || orig != nullptr || hook.installed())
        return fail("install accepted null detour");

    orig = reinterpret_cast<void*>(static_cast<std::uintptr_t>(0x1u));
    if (hook.install(&null_vtable_obj, 0u, reinterpret_cast<void*>(&fake_vise_detour), &orig) ||
        orig != nullptr || hook.installed()) {
        return fail("install accepted object with null vtable");
    }

    // Slot 1 is nullptr.
    orig = reinterpret_cast<void*>(static_cast<std::uintptr_t>(0x1u));
    if (hook.install(&obj, 1u, reinterpret_cast<void*>(&fake_vise_detour), &orig) ||
        orig != nullptr || hook.installed()) {
        return fail("install accepted null vtable slot");
    }

    // Self-chaining guard: detour equals current slot target.
    orig = reinterpret_cast<void*>(static_cast<std::uintptr_t>(0x1u));
    if (hook.install(&obj, 0u, reinterpret_cast<void*>(&fake_original), &orig) ||
        orig != nullptr || hook.installed()) {
        return fail("install allowed self-chaining detour equal to current slot");
    }

    return 0;
}

int test_normal_install_move_and_uninstall()
{
    g_orig_calls = 0;
    g_vise_detour_calls = 0;
    g_vise_active = true;
    g_vise_next = nullptr;

    std::array<void*, 4> vtable{};
    vtable[0] = reinterpret_cast<void*>(&fake_original);
    vtable[1] = reinterpret_cast<void*>(&fake_original_secondary);
    FakeObject obj{vtable.data()};

    VtableSlotHook hook;
    void* orig = nullptr;
    if (!hook.install(&obj, 0u, reinterpret_cast<void*>(&fake_vise_detour), &orig))
        return fail("normal install failed");

    if (!hook.installed() ||
        orig != reinterpret_cast<void*>(&fake_original) ||
        hook.original() != orig ||
        hook.detour() != reinterpret_cast<void*>(&fake_vise_detour) ||
        vtable[0] != reinterpret_cast<void*>(&fake_vise_detour)) {
        return fail("state inconsistent after normal install");
    }

    // Double install must fail without disturbing existing hook.
    void* dup_orig = reinterpret_cast<void*>(static_cast<std::uintptr_t>(0x1u));
    if (hook.install(&obj, 0u, reinterpret_cast<void*>(&fake_vise_detour), &dup_orig) ||
        dup_orig != nullptr ||
        !hook.installed() ||
        hook.original() != orig) {
        return fail("double install was not rejected cleanly");
    }

    g_vise_next = reinterpret_cast<ComputeFn>(orig);
    if (invoke_slot(&obj, 0u, 5) != 115 || g_vise_detour_calls != 1 || g_orig_calls != 1)
        return fail("hooked dispatch returned unexpected result");

    // Move-construct and move-assign transfer ownership without restoring prematurely.
    VtableSlotHook moved_ctor(std::move(hook));
    if (hook.installed() || !moved_ctor.installed() ||
        moved_ctor.original() != orig ||
        moved_ctor.detour() != reinterpret_cast<void*>(&fake_vise_detour)) {
        return fail("move constructor did not transfer ownership cleanly");
    }

    VtableSlotHook moved_assign;
    moved_assign = std::move(moved_ctor);
    if (moved_ctor.installed() || !moved_assign.installed() ||
        vtable[0] != reinterpret_cast<void*>(&fake_vise_detour)) {
        return fail("move assignment did not transfer ownership cleanly");
    }

    const VtableSlotUninstallResult res = moved_assign.uninstall();
    if (res.status != VtableUninstallStatus::restored ||
        res.observed != reinterpret_cast<void*>(&fake_vise_detour) ||
        res.expected_detour != reinterpret_cast<void*>(&fake_vise_detour) ||
        res.original != reinterpret_cast<void*>(&fake_original)) {
        return fail("normal uninstall did not report restored with expected metadata");
    }

    if (moved_assign.installed() || moved_assign.original() != nullptr ||
        moved_assign.detour() != nullptr ||
        vtable[0] != reinterpret_cast<void*>(&fake_original) ||
        vtable[1] != reinterpret_cast<void*>(&fake_original_secondary)) {
        return fail("normal uninstall did not restore slot and clear state");
    }

    // Double uninstall is a safe no-op.
    const VtableSlotUninstallResult res2 = moved_assign.uninstall();
    if (res2.status != VtableUninstallStatus::not_installed ||
        vtable[0] != reinterpret_cast<void*>(&fake_original)) {
        return fail("double uninstall did not return not_installed");
    }

    if (invoke_slot(&obj, 0u, 5) != 15 || g_vise_detour_calls != 1 || g_orig_calls != 2)
        return fail("post-uninstall call did not invoke original directly");

    return 0;
}

int test_chained_third_party_hook_preserved()
{
    g_orig_calls = 0;
    g_vise_detour_calls = 0;
    g_third_party_calls = 0;
    g_vise_active = true;
    g_vise_next = nullptr;
    g_third_party_next = nullptr;

    std::array<void*, 4> vtable{};
    vtable[0] = reinterpret_cast<void*>(&fake_original);
    FakeObject obj{vtable.data()};

    VtableSlotHook vise_hook;
    void* orig = nullptr;
    if (!vise_hook.install(&obj, 0u, reinterpret_cast<void*>(&fake_vise_detour), &orig))
        return fail("chained test: VISE install failed");
    g_vise_next = reinterpret_cast<ComputeFn>(orig);

    // Third-party overlay (Steam / RTSS / ReShade) chains onto slot 0 after VISE.
    g_third_party_next = reinterpret_cast<ComputeFn>(vtable[0]);
    vtable[0] = reinterpret_cast<void*>(&fake_third_party_detour);

    // While both hooks are active: third_party (+1000) -> vise (+100) -> original (+10).
    if (invoke_slot(&obj, 0u, 5) != 1115 ||
        g_third_party_calls != 1 || g_vise_detour_calls != 1 || g_orig_calls != 1) {
        return fail("chained test: active chain dispatch returned unexpected result");
    }

    // VISE uninstalls: CAS must detect third_party_detour != vise_detour and
    // leave slot 0 untouched instead of clobbering the third-party hook.
    g_vise_active = false;
    const VtableSlotUninstallResult res = vise_hook.uninstall();
    if (res.status != VtableUninstallStatus::chained_preserved ||
        res.observed != reinterpret_cast<void*>(&fake_third_party_detour) ||
        res.expected_detour != reinterpret_cast<void*>(&fake_vise_detour) ||
        res.original != reinterpret_cast<void*>(&fake_original)) {
        return fail("chained test: uninstall did not report chained_preserved");
    }

    if (vtable[0] != reinterpret_cast<void*>(&fake_third_party_detour))
        return fail("chained test: uninstall clobbered third-party vtable slot");

    if (vise_hook.installed() || vise_hook.original() != nullptr ||
        vise_hook.detour() != nullptr) {
        return fail("chained test: uninstall left stale internal state");
    }

    // Double uninstall after chained uninstall must still preserve third_party_detour.
    const VtableSlotUninstallResult res2 = vise_hook.uninstall();
    if (res2.status != VtableUninstallStatus::not_installed ||
        vtable[0] != reinterpret_cast<void*>(&fake_third_party_detour)) {
        return fail("chained test: double uninstall disturbed third-party vtable slot");
    }

    // Calling through slot 0 after VISE uninstall: third_party (+1000) -> vise
    // pass-through (+0) -> original (+10) = 1015, no crash and no broken chain.
    if (invoke_slot(&obj, 0u, 5) != 1015 ||
        g_third_party_calls != 2 || g_vise_detour_calls != 2 || g_orig_calls != 2) {
        return fail("chained test: post-uninstall pass-through chain failed");
    }

    return 0;
}

struct MockProtectState {
    bool allow_protect = true;
    int protect_calls = 0;
    int restore_calls = 0;
    void** fail_on_slot = nullptr;
    void** chain_slot_on_fail = nullptr;
    void* chain_target = nullptr;
};

bool mock_make_writable(void** slot, void* ctx, std::uintptr_t* out_prev) noexcept
{
    auto& state = *static_cast<MockProtectState*>(ctx);
    ++state.protect_calls;
    if (!state.allow_protect || (state.fail_on_slot != nullptr && slot == state.fail_on_slot)) {
        if (state.chain_slot_on_fail != nullptr && state.chain_target != nullptr)
            *state.chain_slot_on_fail = state.chain_target;
        return false;
    }
    if (out_prev != nullptr)
        *out_prev = 0x42u;
    return true;
}

void mock_restore_protect(void**, void* ctx, std::uintptr_t) noexcept
{
    auto& state = *static_cast<MockProtectState*>(ctx);
    ++state.restore_calls;
}

int test_protect_failure_handling()
{
    std::array<void*, 4> vtable{};
    vtable[0] = reinterpret_cast<void*>(&fake_original);
    FakeObject obj{vtable.data()};

    MockProtectState state{};
    state.allow_protect = false;
    const VtableSlotProtectOps ops{&mock_make_writable, &mock_restore_protect, &state};

    VtableSlotHook hook;
    void* orig = nullptr;
    if (hook.install(&obj, 0u, reinterpret_cast<void*>(&fake_vise_detour), &orig, &ops) ||
        hook.installed() || orig != nullptr ||
        vtable[0] != reinterpret_cast<void*>(&fake_original)) {
        return fail("install should fail cleanly when protect fails");
    }

    state.allow_protect = true;
    if (!hook.install(&obj, 0u, reinterpret_cast<void*>(&fake_vise_detour), &orig, &ops))
        return fail("install failed when protect succeeded");

    state.allow_protect = false;
    const VtableSlotUninstallResult res = hook.uninstall(&ops);
    if (res.status != VtableUninstallStatus::protect_failed ||
        res.expected_detour != reinterpret_cast<void*>(&fake_vise_detour) ||
        res.original != reinterpret_cast<void*>(&fake_original) ||
        hook.installed() || hook.original() != nullptr || hook.detour() != nullptr) {
        return fail("uninstall did not handle protect_failed cleanly");
    }

    const VtableSlotUninstallResult res2 = hook.uninstall(&ops);
    if (res2.status != VtableUninstallStatus::not_installed)
        return fail("double uninstall after protect_failed did not return not_installed");

    return 0;
}

int test_pair_partial_install_rollback_and_chained_uninstall()
{
    constexpr std::size_t kPresentSlot = 8u;
    constexpr std::size_t kResizeSlot = 13u;

    // Case A: ResizeBuffers slot is null -> second hook fails -> rollback must
    // restore Present slot AND clear original_first.
    {
        std::array<void*, 16> vtable{};
        vtable[kPresentSlot] = reinterpret_cast<void*>(&fake_original);
        vtable[kResizeSlot] = nullptr;
        FakeObject obj{vtable.data()};

        VtableHookPair pair{};
        if (pair.install(&obj,
                         kPresentSlot,
                         reinterpret_cast<void*>(&fake_vise_detour),
                         kResizeSlot,
                         reinterpret_cast<void*>(&fake_vise_secondary_detour))) {
            return fail("pair install unexpectedly succeeded with null second slot");
        }

        if (pair.installed ||
            pair.first_hook.installed() ||
            pair.second_hook.installed() ||
            pair.original_first != nullptr ||
            pair.original_second != nullptr ||
            vtable[kPresentSlot] != reinterpret_cast<void*>(&fake_original)) {
            return fail("pair rollback did not restore first slot and clear original_first");
        }
    }

    // Case B: Second slot protect fails while a third-party hook raced onto
    // Present before rollback -> rollback must preserve third-party hook AND
    // keep original_first non-null for safe pass-through.
    {
        std::array<void*, 16> vtable{};
        vtable[kPresentSlot] = reinterpret_cast<void*>(&fake_original);
        vtable[kResizeSlot] = reinterpret_cast<void*>(&fake_original_secondary);
        FakeObject obj{vtable.data()};

        MockProtectState state{};
        state.fail_on_slot = &vtable[kResizeSlot];
        state.chain_slot_on_fail = &vtable[kPresentSlot];
        state.chain_target = reinterpret_cast<void*>(&fake_third_party_detour);
        const VtableSlotProtectOps ops{&mock_make_writable, &mock_restore_protect, &state};

        VtableHookPair pair{};
        if (pair.install(&obj,
                         kPresentSlot,
                         reinterpret_cast<void*>(&fake_vise_detour),
                         kResizeSlot,
                         reinterpret_cast<void*>(&fake_vise_secondary_detour),
                         &ops)) {
            return fail("pair install unexpectedly succeeded when second slot protect failed");
        }

        if (pair.installed ||
            pair.first_hook.installed() ||
            pair.second_hook.installed() ||
            vtable[kPresentSlot] != reinterpret_cast<void*>(&fake_third_party_detour) ||
            pair.original_first != reinterpret_cast<void*>(&fake_original) ||
            pair.original_second != nullptr) {
            return fail("chained rollback did not preserve third-party hook and pass-through original");
        }
    }

    // Case C: Full pair install + normal uninstall clears both slots & globals.
    {
        std::array<void*, 16> vtable{};
        vtable[kPresentSlot] = reinterpret_cast<void*>(&fake_original);
        vtable[kResizeSlot] = reinterpret_cast<void*>(&fake_original_secondary);
        FakeObject obj{vtable.data()};

        VtableHookPair pair{};
        // Same-slot guard.
        if (pair.install(&obj,
                         kPresentSlot,
                         reinterpret_cast<void*>(&fake_vise_detour),
                         kPresentSlot,
                         reinterpret_cast<void*>(&fake_vise_secondary_detour))) {
            return fail("pair install accepted identical first and second slots");
        }

        if (!pair.install(&obj,
                          kPresentSlot,
                          reinterpret_cast<void*>(&fake_vise_detour),
                          kResizeSlot,
                          reinterpret_cast<void*>(&fake_vise_secondary_detour))) {
            return fail("full pair install failed");
        }

        if (!pair.installed ||
            pair.original_first != reinterpret_cast<void*>(&fake_original) ||
            pair.original_second != reinterpret_cast<void*>(&fake_original_secondary)) {
            return fail("full pair install state inconsistent");
        }

        const auto res = pair.uninstall();
        if (res.first.status != VtableUninstallStatus::restored ||
            res.second.status != VtableUninstallStatus::restored ||
            pair.installed ||
            pair.original_first != nullptr ||
            pair.original_second != nullptr ||
            vtable[kPresentSlot] != reinterpret_cast<void*>(&fake_original) ||
            vtable[kResizeSlot] != reinterpret_cast<void*>(&fake_original_secondary)) {
            return fail("full pair uninstall did not restore slots and clear originals");
        }

        const auto res2 = pair.uninstall();
        if (res2.first.status != VtableUninstallStatus::not_installed ||
            res2.second.status != VtableUninstallStatus::not_installed) {
            return fail("double pair uninstall did not return not_installed");
        }
    }

    // Case D: Full pair install + chained Present + unchained ResizeBuffers.
    {
        std::array<void*, 16> vtable{};
        vtable[kPresentSlot] = reinterpret_cast<void*>(&fake_original);
        vtable[kResizeSlot] = reinterpret_cast<void*>(&fake_original_secondary);
        FakeObject obj{vtable.data()};

        VtableHookPair pair{};
        if (!pair.install(&obj,
                          kPresentSlot,
                          reinterpret_cast<void*>(&fake_vise_detour),
                          kResizeSlot,
                          reinterpret_cast<void*>(&fake_vise_secondary_detour))) {
            return fail("case D pair install failed");
        }

        vtable[kPresentSlot] = reinterpret_cast<void*>(&fake_third_party_detour);

        const auto res = pair.uninstall();
        if (res.first.status != VtableUninstallStatus::chained_preserved ||
            res.second.status != VtableUninstallStatus::restored ||
            pair.installed ||
            vtable[kPresentSlot] != reinterpret_cast<void*>(&fake_third_party_detour) ||
            vtable[kResizeSlot] != reinterpret_cast<void*>(&fake_original_secondary) ||
            pair.original_first != reinterpret_cast<void*>(&fake_original) ||
            pair.original_second != nullptr) {
            return fail("case D chained pair uninstall handled mixed slots incorrectly");
        }
    }

    return 0;
}

} // namespace

int main()
{
    if (const int rc = test_null_and_invalid_inputs(); rc != 0)
        return rc;
    if (const int rc = test_normal_install_move_and_uninstall(); rc != 0)
        return rc;
    if (const int rc = test_chained_third_party_hook_preserved(); rc != 0)
        return rc;
    if (const int rc = test_protect_failure_handling(); rc != 0)
        return rc;
    if (const int rc = test_pair_partial_install_rollback_and_chained_uninstall(); rc != 0)
        return rc;

    std::printf("VISE portable vtable hook tests: CAS install/uninstall, "
                "chained-hook preservation, protect failure, and pair rollback passed\n");
    return 0;
}
