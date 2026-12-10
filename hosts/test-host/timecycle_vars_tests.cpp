// VISE::_SET_TIMECYCLE_VAR_OVERRIDE, VISE::_CLEAR_TIMECYCLE_VAR_OVERRIDE and
// VISE::_GET_TIMECYCLE_VAR driven with a fake frame array and name table: the
// override written after the game's update and only there, replacing and
// clearing it, the game's own value read back, unknown variables, the slot
// limit, argument and thread checks, the natives turning themselves off after
// a fault (also after a core restart), and the hook read from code pattern
// results.

#include <vise/timecycle_vars.hpp>

#include <array>
#include <atomic>
#include <bit>
#include <cmath>
#include <cstdint>
#include <cstdio>
#include <limits>
#include <thread>
#include <vector>

namespace {

using namespace vise::core;

#define CHECK(...)                                                                \
    do {                                                                          \
        if (!(__VA_ARGS__)) {                                                     \
            std::fprintf(stderr, "%s:%d: %s\n", __func__, __LINE__, #__VA_ARGS__); \
            return false;                                                         \
        }                                                                         \
    } while (false)

constexpr uint32_t kVignette = 0x11111111u;
constexpr uint32_t kGrade = 0x22222222u;
constexpr uint32_t kUnknown = 0x33333333u;
constexpr uint32_t kFar = 0x44444444u; // its index lies past the frame

struct Fake {
    std::array<float, 128> frame{};
    std::array<TimecycleVarName, 80> names{};
    TimecycleVarName* names_ptr = nullptr;
    uint16_t count = 0u;
    bool thread_ok = true;
    int faults = 0;
};

Fake g_fake;

bool fake_thread_ready() noexcept
{
    return g_fake.thread_ok;
}

void fake_on_fault(const void*, const FaultReport&) noexcept
{
    ++g_fake.faults;
}

void reset_fake()
{
    g_fake = Fake{};
    g_fake.names[0] = {kVignette, 3u};
    g_fake.names[1] = {kGrade, 7u};
    g_fake.names[2] = {kFar, 500u};
    // Fillers for the slot limit test, at indexes 20 and up.
    for (uint32_t i = 3u; i < g_fake.names.size(); ++i)
        g_fake.names[i] = {0x50000000u + i, 17u + i};
    g_fake.names_ptr = g_fake.names.data();
    g_fake.count = static_cast<uint16_t>(g_fake.names.size());
    for (std::size_t i = 0; i < g_fake.frame.size(); ++i)
        g_fake.frame[i] = static_cast<float>(i);
}

void make_native(TimecycleVarsNative& native)
{
    native.game.frame = g_fake.frame.data();
    native.game.frame_capacity = static_cast<uint32_t>(g_fake.frame.size());
    native.game.names = &g_fake.names_ptr;
    native.game.name_count = &g_fake.count;
    native.thread_ready = &fake_thread_ready;
    native.on_fault = &fake_on_fault;
}

// The game's own frame: what the weather copy leaves before the modifiers.
void game_frame(float vignette, float grade)
{
    g_fake.frame[3] = vignette;
    g_fake.frame[7] = grade;
}

vise_status_t set(TimecycleVarsNative& native, uint32_t var, float value, uint64_t& result)
{
    NativeCallContext ctx;
    ctx.push_u64(var);
    ctx.push_f32(value);
    const vise_status_t status = timecycle_var_set_native(&native, ctx);
    result = ctx.returns[0];
    return status;
}

vise_status_t clear(TimecycleVarsNative& native, uint32_t var, uint64_t& result)
{
    NativeCallContext ctx;
    ctx.push_u64(var);
    const vise_status_t status = timecycle_var_clear_native(&native, ctx);
    result = ctx.returns[0];
    return status;
}

vise_status_t get(TimecycleVarsNative& native, uint32_t var, float& result)
{
    NativeCallContext ctx;
    ctx.push_u64(var);
    const vise_status_t status = timecycle_var_get_native(&native, ctx);
    result = std::bit_cast<float>(static_cast<uint32_t>(ctx.returns[0]));
    return status;
}

bool test_override_written_after_the_update()
{
    reset_fake();
    TimecycleVarsNative native;
    make_native(native);
    game_frame(0.3f, 1.0f);

    uint64_t ok = 9u;
    CHECK(set(native, kVignette, 0.0f, ok) == VISE_OK);
    CHECK(ok == 1u);
    // Nothing is written outside the frame hook.
    CHECK(g_fake.frame[3] == 0.3f);
    CHECK(native.frames.load() == 0u);

    apply_timecycle_overrides(native);
    CHECK(g_fake.frame[3] == 0.0f);
    CHECK(g_fake.frame[7] == 1.0f);
    CHECK(g_fake.frame[2] == 2.0f);
    CHECK(g_fake.frame[4] == 4.0f);
    CHECK(native.frames.load() == 1u);

    // Next frame: the game writes its value again, the hook holds ours.
    game_frame(0.35f, 1.0f);
    apply_timecycle_overrides(native);
    CHECK(g_fake.frame[3] == 0.0f);
    CHECK(native.frames.load() == 2u);

    // The game's own value of the last frame.
    float seen = -1.0f;
    CHECK(get(native, kVignette, seen) == VISE_OK);
    CHECK(seen == 0.35f);
    return true;
}

bool test_get_before_the_first_frame_and_without_override()
{
    reset_fake();
    TimecycleVarsNative native;
    make_native(native);
    game_frame(0.3f, 0.8f);

    float seen = -1.0f;
    CHECK(get(native, kGrade, seen) == VISE_OK);
    CHECK(seen == 0.8f);

    uint64_t ok = 0u;
    CHECK(set(native, kGrade, 0.0f, ok) == VISE_OK && ok == 1u);
    // No frame since the set: the array still holds the game's value.
    CHECK(get(native, kGrade, seen) == VISE_OK);
    CHECK(seen == 0.8f);
    return true;
}

bool test_set_again_replaces()
{
    reset_fake();
    TimecycleVarsNative native;
    make_native(native);
    uint64_t ok = 0u;
    CHECK(set(native, kVignette, 0.1f, ok) == VISE_OK && ok == 1u);
    CHECK(set(native, kVignette, 0.2f, ok) == VISE_OK && ok == 1u);
    CHECK(native.used.load() == 1u);
    apply_timecycle_overrides(native);
    CHECK(g_fake.frame[3] == 0.2f);
    return true;
}

bool test_clear_gives_it_back()
{
    reset_fake();
    TimecycleVarsNative native;
    make_native(native);
    uint64_t ok = 0u;
    CHECK(set(native, kVignette, 0.0f, ok) == VISE_OK && ok == 1u);
    CHECK(set(native, kGrade, 0.0f, ok) == VISE_OK && ok == 1u);
    CHECK(clear(native, kVignette, ok) == VISE_OK);
    CHECK(ok == 1u);
    CHECK(native.used.load() == 2u); // freed by the next frame
    CHECK(clear(native, kVignette, ok) == VISE_OK);
    CHECK(ok == 0u); // already cleared

    game_frame(0.3f, 1.0f);
    apply_timecycle_overrides(native);
    CHECK(g_fake.frame[3] == 0.3f);
    CHECK(g_fake.frame[7] == 0.0f);
    CHECK(native.used.load() == 1u);

    CHECK(clear(native, kVignette, ok) == VISE_OK);
    CHECK(ok == 0u);
    CHECK(clear(native, kGrade, ok) == VISE_OK && ok == 1u);

    // A cleared override is not written; with none left the hook writes nothing.
    game_frame(0.3f, 1.0f);
    apply_timecycle_overrides(native);
    CHECK(g_fake.frame[3] == 0.3f);
    CHECK(g_fake.frame[7] == 1.0f);
    CHECK(native.used.load() == 0u);
    game_frame(0.3f, 1.0f);
    apply_timecycle_overrides(native);
    CHECK(native.frames.load() == 1u);

    // A freed slot is used again.
    CHECK(set(native, kGrade, 0.5f, ok) == VISE_OK && ok == 1u);
    apply_timecycle_overrides(native);
    CHECK(g_fake.frame[7] == 0.5f);
    return true;
}

bool test_get_after_clear_gives_the_games_value()
{
    reset_fake();
    TimecycleVarsNative native;
    make_native(native);
    uint64_t ok = 0u;
    float seen = 0.0f;
    CHECK(set(native, kVignette, 0.0f, ok) == VISE_OK && ok == 1u);
    game_frame(0.3f, 1.0f);
    apply_timecycle_overrides(native);
    CHECK(g_fake.frame[3] == 0.0f);

    // Cleared before the game's next update: the frame still has the
    // override, but GET gives the game's own value.
    CHECK(clear(native, kVignette, ok) == VISE_OK && ok == 1u);
    CHECK(g_fake.frame[3] == 0.0f);
    CHECK(get(native, kVignette, seen) == VISE_OK);
    CHECK(seen == 0.3f);

    // The next frame keeps the game's value, and GET reads it from the frame.
    game_frame(0.4f, 1.0f);
    apply_timecycle_overrides(native);
    CHECK(g_fake.frame[3] == 0.4f);
    CHECK(native.used.load() == 0u);
    CHECK(get(native, kVignette, seen) == VISE_OK);
    CHECK(seen == 0.4f);

    // Cleared and set again before the next frame (a script reloading): the
    // override goes on being written, in the same slot.
    CHECK(set(native, kVignette, 0.1f, ok) == VISE_OK && ok == 1u);
    game_frame(0.3f, 1.0f);
    apply_timecycle_overrides(native);
    CHECK(clear(native, kVignette, ok) == VISE_OK && ok == 1u);
    CHECK(set(native, kVignette, 0.2f, ok) == VISE_OK && ok == 1u);
    CHECK(native.used.load() == 1u);
    game_frame(0.3f, 1.0f);
    apply_timecycle_overrides(native);
    CHECK(g_fake.frame[3] == 0.2f);
    CHECK(get(native, kVignette, seen) == VISE_OK);
    CHECK(seen == 0.3f);
    return true;
}

bool test_unknown_variables()
{
    reset_fake();
    TimecycleVarsNative native;
    make_native(native);
    uint64_t ok = 9u;
    CHECK(set(native, kUnknown, 0.0f, ok) == VISE_OK);
    CHECK(ok == 0u);
    CHECK(clear(native, kUnknown, ok) == VISE_OK);
    CHECK(ok == 0u);
    float seen = 0.0f;
    CHECK(get(native, kUnknown, seen) == VISE_OK);
    CHECK(std::isnan(seen));

    // An index past the frame is no variable either.
    CHECK(set(native, kFar, 0.0f, ok) == VISE_OK);
    CHECK(ok == 0u);
    CHECK(native.used.load() == 0u);

    // A table that isn't there yet, or a count no table has.
    g_fake.names_ptr = nullptr;
    CHECK(set(native, kVignette, 0.0f, ok) == VISE_OK);
    CHECK(ok == 0u);
    g_fake.names_ptr = g_fake.names.data();
    g_fake.count = 1u;
    CHECK(set(native, kGrade, 0.0f, ok) == VISE_OK);
    CHECK(ok == 0u); // the second entry is past the count
    CHECK(!native.disabled.load());
    return true;
}

bool test_slot_limit()
{
    reset_fake();
    TimecycleVarsNative native;
    make_native(native);
    uint64_t ok = 0u;
    for (uint32_t i = 0u; i < timecycle_max_overrides; ++i) {
        CHECK(set(native, 0x50000000u + 3u + i, 1.5f, ok) == VISE_OK);
        CHECK(ok == 1u);
    }
    CHECK(set(native, kVignette, 0.0f, ok) == VISE_OK);
    CHECK(ok == 0u);
    // A variable that has a slot can still change.
    CHECK(set(native, 0x50000003u, 2.5f, ok) == VISE_OK && ok == 1u);
    apply_timecycle_overrides(native);
    CHECK(g_fake.frame[20] == 2.5f);
    CHECK(g_fake.frame[21] == 1.5f);
    CHECK(g_fake.frame[3] == 3.0f);
    // A cleared variable's slot is free from the next frame on.
    CHECK(clear(native, 0x50000004u, ok) == VISE_OK && ok == 1u);
    CHECK(set(native, kVignette, 0.0f, ok) == VISE_OK);
    CHECK(ok == 0u);
    apply_timecycle_overrides(native);
    CHECK(set(native, kVignette, 0.0f, ok) == VISE_OK);
    CHECK(ok == 1u);
    return true;
}

bool test_bad_arguments_touch_nothing()
{
    reset_fake();
    TimecycleVarsNative native;
    make_native(native);
    uint64_t ok = 0u;
    CHECK(set(native, kVignette, std::numeric_limits<float>::quiet_NaN(), ok) ==
          VISE_ERR_INVALID_ARG);
    CHECK(set(native, kVignette, std::numeric_limits<float>::infinity(), ok) ==
          VISE_ERR_INVALID_ARG);
    NativeCallContext one;
    one.push_u64(kVignette);
    CHECK(timecycle_var_set_native(&native, one) == VISE_ERR_INVALID_ARG);
    NativeCallContext two;
    two.push_u64(kVignette);
    two.push_u64(0u);
    CHECK(timecycle_var_clear_native(&native, two) == VISE_ERR_INVALID_ARG);
    CHECK(timecycle_var_get_native(&native, two) == VISE_ERR_INVALID_ARG);
    CHECK(native.used.load() == 0u);
    return true;
}

bool test_wrong_thread()
{
    reset_fake();
    TimecycleVarsNative native;
    make_native(native);
    g_fake.thread_ok = false;
    uint64_t ok = 0u;
    float seen = 0.0f;
    CHECK(set(native, kVignette, 0.0f, ok) == VISE_ERR_UNAVAILABLE);
    CHECK(clear(native, kVignette, ok) == VISE_ERR_UNAVAILABLE);
    CHECK(get(native, kVignette, seen) == VISE_ERR_UNAVAILABLE);
    CHECK(native.used.load() == 0u);
    return true;
}

bool test_not_set_up()
{
    reset_fake();
    TimecycleVarsNative native;
    uint64_t ok = 0u;
    CHECK(set(native, kVignette, 0.0f, ok) == VISE_ERR_INTERNAL);
    NativeCallContext ctx;
    ctx.push_u64(kVignette);
    CHECK(timecycle_var_get_native(nullptr, ctx) == VISE_ERR_INTERNAL);
    // The frame hook with nothing set up writes nothing.
    apply_timecycle_overrides(native);
    return true;
}

bool test_fault_disables()
{
#if defined(_WIN32) && defined(_MSC_VER)
    reset_fake();
    TimecycleVarsNative native;
    make_native(native);
    // A table pointer to memory nobody owns: the lookup faults.
    g_fake.names_ptr = reinterpret_cast<TimecycleVarName*>(uintptr_t{0x10});
    uint64_t ok = 0u;
    CHECK(set(native, kVignette, 0.0f, ok) == VISE_ERR_INTERNAL);
    CHECK(g_fake.faults == 1);
    CHECK(native.disabled.load());

    g_fake.names_ptr = g_fake.names.data();
    float seen = 0.0f;
    CHECK(get(native, kVignette, seen) == VISE_ERR_UNAVAILABLE);
    CHECK(clear(native, kVignette, ok) == VISE_ERR_UNAVAILABLE);
    CHECK(g_fake.faults == 1);
#endif
    return true;
}

// The fault latch outlives the state: the natives of a core started again in
// the same game stay off, and a latch nothing faulted on leaves them working.
bool test_fault_latch_outlives_a_restart()
{
#if defined(_WIN32) && defined(_MSC_VER)
    reset_fake();
    std::atomic<bool> latch{false};
    uint64_t ok = 0u;
    {
        TimecycleVarsNative first;
        make_native(first);
        first.fault_latch = &latch;
        g_fake.names_ptr = reinterpret_cast<TimecycleVarName*>(uintptr_t{0x10});
        CHECK(set(first, kVignette, 0.0f, ok) == VISE_ERR_INTERNAL);
        CHECK(latch.load());
    }

    g_fake.names_ptr = g_fake.names.data();
    TimecycleVarsNative restarted;
    make_native(restarted);
    restarted.fault_latch = &latch;
    float seen = 0.0f;
    CHECK(set(restarted, kVignette, 0.0f, ok) == VISE_ERR_UNAVAILABLE);
    CHECK(get(restarted, kVignette, seen) == VISE_ERR_UNAVAILABLE);
    CHECK(clear(restarted, kVignette, ok) == VISE_ERR_UNAVAILABLE);
    CHECK(g_fake.faults == 1);

    std::atomic<bool> clean{false};
    TimecycleVarsNative fresh;
    make_native(fresh);
    fresh.fault_latch = &clean;
    CHECK(set(fresh, kVignette, 0.0f, ok) == VISE_OK && ok == 1u);
    CHECK(!clean.load());
#endif
    return true;
}

bool test_resolve()
{
    TimecycleVarsHook hook{};
    hook.update = 0x100u;
    hook.frame = 0x800u;
    hook.names = 0x900u;
    hook.name_count = 0x908u;

    TimecycleVarsGame game{};
    CHECK(resolve_timecycle_vars(hook, 0x140000000ull, 0x1000u, game));
    CHECK(reinterpret_cast<uintptr_t>(game.frame) == uintptr_t{0x140000800ull});
    CHECK(game.frame_capacity == 0x200u);
    CHECK(reinterpret_cast<uintptr_t>(game.names) == uintptr_t{0x140000900ull});
    CHECK(reinterpret_cast<uintptr_t>(game.name_count) == uintptr_t{0x140000908ull});

    TimecycleVarsGame untouched{};
    TimecycleVarsHook bad = hook;
    bad.frame = 0x802u; // not 4-byte aligned
    CHECK(!resolve_timecycle_vars(bad, 0x140000000ull, 0x1000u, untouched));
    bad = hook;
    bad.frame = 0x1000u;
    CHECK(!resolve_timecycle_vars(bad, 0x140000000ull, 0x1000u, untouched));
    bad = hook;
    bad.names = 0xFFCu; // the pointer would run past the image
    CHECK(!resolve_timecycle_vars(bad, 0x140000000ull, 0x1000u, untouched));
    bad = hook;
    bad.name_count = 0u;
    CHECK(!resolve_timecycle_vars(bad, 0x140000000ull, 0x1000u, untouched));
    CHECK(untouched.frame == nullptr);
    return true;
}

bool test_from_located()
{
    TimecycleVarsHook profile{};
    profile.update_move_len = 6u;
    LocatorStep update{};
    update.name = "update";
    update.scan = "41 57 41 56 41 54 56 ?? 53";
    profile.locate.push_back(update);

    LocatorResult located{};
    located.ok = true;
    located.found.push_back({"update", 0x100u});
    located.found.push_back({"frame", 0x800u});
    located.found.push_back({"names", 0x900u});
    located.found.push_back({"name_count", 0x908u});

    TimecycleVarsHook out{};
    CHECK(timecycle_vars_from_located(located, profile, out));
    CHECK(out.update == 0x100u);
    CHECK(out.frame == 0x800u);
    CHECK(out.names == 0x900u);
    CHECK(out.name_count == 0x908u);
    CHECK(out.update_move_len == 6u);
    CHECK((out.update_prologue == std::vector<uint8_t>{0x41, 0x57, 0x41, 0x56, 0x41, 0x54}));

    // The moved bytes must all be literal in the pattern.
    TimecycleVarsHook wild = profile;
    wild.update_move_len = 8u;
    TimecycleVarsHook untouched{};
    CHECK(!timecycle_vars_from_located(located, wild, untouched));
    // and the pattern long enough, and the length one NearHook takes.
    TimecycleVarsHook too_long = profile;
    too_long.update_move_len = 12u;
    CHECK(!timecycle_vars_from_located(located, too_long, untouched));
    TimecycleVarsHook too_short = profile;
    too_short.update_move_len = 4u;
    CHECK(!timecycle_vars_from_located(located, too_short, untouched));

    LocatorResult partial = located;
    partial.found.pop_back();
    CHECK(!timecycle_vars_from_located(partial, profile, untouched));
    LocatorResult failed{};
    CHECK(!timecycle_vars_from_located(failed, profile, untouched));
    CHECK(untouched.update == 0u);
    CHECK(untouched.update_prologue.empty());
    return true;
}


bool test_apply_stops_when_disabled_or_latched()
{
    reset_fake();
    TimecycleVarsNative native;
    make_native(native);
    game_frame(0.3f, 1.0f);

    uint64_t ok = 0u;
    CHECK(set(native, kVignette, 0.0f, ok) == VISE_OK && ok == 1u);
    apply_timecycle_overrides(native);
    CHECK(g_fake.frame[3] == 0.0f);
    CHECK(native.frames.load() == 1u);

    // Once disabled, the frame hook must stop overwriting the game's frame array.
    native.disabled.store(true, std::memory_order_release);
    game_frame(0.45f, 1.0f);
    apply_timecycle_overrides(native);
    CHECK(g_fake.frame[3] == 0.45f);
    CHECK(native.frames.load() == 1u);

    // Same for the process-wide fault latch (portable across all platforms).
    reset_fake();
    std::atomic<bool> latch{false};
    TimecycleVarsNative latched;
    make_native(latched);
    latched.fault_latch = &latch;
    game_frame(0.25f, 0.9f);
    CHECK(set(latched, kVignette, 0.0f, ok) == VISE_OK && ok == 1u);
    apply_timecycle_overrides(latched);
    CHECK(g_fake.frame[3] == 0.0f);
    CHECK(latched.frames.load() == 1u);

    latch.store(true, std::memory_order_release);
    game_frame(0.6f, 0.9f);
    apply_timecycle_overrides(latched);
    CHECK(g_fake.frame[3] == 0.6f);
    CHECK(latched.frames.load() == 1u);

    float seen = 0.0f;
    CHECK(set(latched, kVignette, 0.1f, ok) == VISE_ERR_UNAVAILABLE);
    CHECK(clear(latched, kVignette, ok) == VISE_ERR_UNAVAILABLE);
    CHECK(get(latched, kVignette, seen) == VISE_ERR_UNAVAILABLE);
    return true;
}

bool test_resolve_hardening()
{
    TimecycleVarsHook hook{};
    hook.update = 0x100u;
    hook.frame = 0x800u;
    hook.names = 0x900u;
    hook.name_count = 0x908u;

    TimecycleVarsGame untouched{};
    // Null image_base and uint64_t wraparound must be rejected.
    CHECK(!resolve_timecycle_vars(hook, 0u, 0x1000u, untouched));
    CHECK(!resolve_timecycle_vars(hook, std::numeric_limits<uint64_t>::max() - 0x100u, 0x1000u,
                                  untouched));
    // Tiny image_size (< sizeof(void*)) must not underflow size subtractions.
    for (uint32_t tiny : {0u, 1u, 2u, 4u, 7u}) {
        TimecycleVarsHook small_hook{};
        small_hook.update = 1u;
        small_hook.frame = 4u;
        small_hook.names = 1u;
        small_hook.name_count = 1u;
        CHECK(!resolve_timecycle_vars(small_hook, 0x140000000ull, tiny, untouched));
    }
    // Frame with fewer than sizeof(float) bytes remaining (zero capacity) must be rejected.
    {
        TimecycleVarsHook zero_cap = hook;
        zero_cap.frame = 0x1000u;
        CHECK(!resolve_timecycle_vars(zero_cap, 0x140000000ull, 0x1002u, untouched));
    }
    // Misaligned image_base makes image_base + hook.frame misaligned even when hook.frame is 4B-aligned.
    CHECK(!resolve_timecycle_vars(hook, 0x140000002ull, 0x1000u, untouched));
    CHECK(untouched.frame == nullptr);

    // Exact upper boundaries must succeed with frame_capacity == 1.
    TimecycleVarsHook exact{};
    exact.update = 0x100u;
    exact.frame = 0x1000u - static_cast<uint32_t>(sizeof(float));
    exact.names = 0x1000u - static_cast<uint32_t>(sizeof(void*));
    exact.name_count = 0x1000u - static_cast<uint32_t>(sizeof(uint16_t));
    TimecycleVarsGame resolved{};
    CHECK(resolve_timecycle_vars(exact, 0x140000000ull, 0x1000u, resolved));
    CHECK(resolved.frame_capacity == 1u);
    return true;
}

bool test_from_located_zero_rva_rejected()
{
    TimecycleVarsHook profile{};
    profile.update_move_len = 6u;
    LocatorStep update{};
    update.name = "update";
    update.scan = "41 57 41 56 41 54 56 57";
    profile.locate.push_back(update);

    for (std::size_t zero_idx = 0u; zero_idx < 4u; ++zero_idx) {
        LocatorResult located{};
        located.ok = true;
        located.found.push_back({"update", zero_idx == 0u ? 0u : 0x100u});
        located.found.push_back({"frame", zero_idx == 1u ? 0u : 0x800u});
        located.found.push_back({"names", zero_idx == 2u ? 0u : 0x900u});
        located.found.push_back({"name_count", zero_idx == 3u ? 0u : 0x908u});

        TimecycleVarsHook untouched{};
        CHECK(!timecycle_vars_from_located(located, profile, untouched));
        CHECK(untouched.update == 0u);
        CHECK(untouched.update_prologue.empty());
    }
    return true;
}

bool test_slot_index_bit31_boundary()
{
    reset_fake();
    constexpr uint32_t kBit31 = 0x61111111u;
    constexpr uint32_t kMaxU32 = 0x62222222u;
    g_fake.names[0] = {kBit31, 0x7FFFFFFFu};
    g_fake.names[1] = {kMaxU32, 0xFFFFFFFFu};
    g_fake.count = 2u;

    TimecycleVarsNative native;
    make_native(native);
    // Artificially huge frame_capacity to ensure bit-31 packing guard triggers independently.
    native.game.frame_capacity = 0xFFFFFFFFu;

    uint64_t ok = 9u;
    float seen = 0.0f;
    CHECK(set(native, kBit31, 1.0f, ok) == VISE_OK && ok == 0u);
    CHECK(set(native, kMaxU32, 1.0f, ok) == VISE_OK && ok == 0u);
    CHECK(get(native, kBit31, seen) == VISE_OK && std::isnan(seen));
    CHECK(native.used.load() == 0u);

    // A corrupted slot whose low 31 bits are 0 (releasing_bit alone) must be ignored safely.
    native.slots[0].store(1ull << 31u, std::memory_order_release);
    native.used.store(1u, std::memory_order_release);
    apply_timecycle_overrides(native);
    CHECK(native.frames.load() == 0u);
    return true;
}

bool test_concurrent_set_clear_get_and_apply()
{
    reset_fake();
    TimecycleVarsNative native;
    make_native(native);

    std::atomic<bool> stop{false};
    std::thread frame_thread([&]() {
        while (!stop.load(std::memory_order_acquire)) {
            apply_timecycle_overrides(native);
            std::this_thread::yield();
        }
    });

    constexpr uint32_t kVars = 12u;
    for (int round = 0; round < 300; ++round) {
        for (uint32_t i = 0u; i < kVars; ++i) {
            const uint32_t hash = 0x50000000u + 3u + i;
            uint64_t ok = 0u;
            float seen = 0.0f;
            CHECK(set(native, hash, static_cast<float>(round) * 0.25f, ok) == VISE_OK);
            CHECK(ok == 1u);
            CHECK(get(native, hash, seen) == VISE_OK);
            CHECK(std::isfinite(seen));
            if (((round + static_cast<int>(i)) & 1) == 0) {
                CHECK(clear(native, hash, ok) == VISE_OK);
                CHECK(ok == 1u);
                // Re-set half of cleared slots immediately to exercise releasing->active CAS.
                if ((i & 1u) == 0u) {
                    CHECK(set(native, hash, 42.0f, ok) == VISE_OK);
                    CHECK(ok == 1u);
                }
            }
        }
    }

    stop.store(true, std::memory_order_release);
    frame_thread.join();

    // Clear all variables and run one final frame; every slot must drain cleanly to 0.
    for (uint32_t i = 0u; i < kVars; ++i) {
        uint64_t ok = 0u;
        CHECK(clear(native, 0x50000000u + 3u + i, ok) == VISE_OK);
    }
    apply_timecycle_overrides(native);
    CHECK(native.used.load(std::memory_order_acquire) == 0u);
    for (const auto& slot : native.slots)
        CHECK(slot.load(std::memory_order_acquire) == 0u);
    return true;
}

} // namespace

int main()
{
    struct Test {
        const char* name;
        bool (*fn)();
    };
    const Test tests[] = {
        {"override_written_after_the_update", test_override_written_after_the_update},
        {"get_before_the_first_frame_and_without_override",
         test_get_before_the_first_frame_and_without_override},
        {"set_again_replaces", test_set_again_replaces},
        {"clear_gives_it_back", test_clear_gives_it_back},
        {"get_after_clear_gives_the_games_value", test_get_after_clear_gives_the_games_value},
        {"unknown_variables", test_unknown_variables},
        {"slot_limit", test_slot_limit},
        {"bad_arguments_touch_nothing", test_bad_arguments_touch_nothing},
        {"wrong_thread", test_wrong_thread},
        {"not_set_up", test_not_set_up},
        {"fault_disables", test_fault_disables},
        {"fault_latch_outlives_a_restart", test_fault_latch_outlives_a_restart},
        {"resolve", test_resolve},
        {"from_located", test_from_located},
        {"apply_stops_when_disabled_or_latched", test_apply_stops_when_disabled_or_latched},
        {"resolve_hardening", test_resolve_hardening},
        {"from_located_zero_rva_rejected", test_from_located_zero_rva_rejected},
        {"slot_index_bit31_boundary", test_slot_index_bit31_boundary},
        {"concurrent_set_clear_get_and_apply", test_concurrent_set_clear_get_and_apply},
    };
    int failed = 0;
    for (const auto& test : tests) {
        const bool ok = test.fn();
        std::printf("%s: %s\n", test.name, ok ? "ok" : "FAILED");
        if (!ok)
            ++failed;
    }
    return failed == 0 ? 0 : 1;
}
