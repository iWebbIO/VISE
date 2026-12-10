#include <vise/objective_text.hpp>

#include <algorithm>
#include <array>
#include <cstdint>
#include <cstdio>
#include <cstring>
#include <string>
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

struct Fake {
    std::vector<std::string> calls;
    int lock_depth = 0;
    uint8_t lock_object = 0;
    bool thread_ok = true;
    bool has_manager = true;
    bool fault_in_set_text = false;
    std::array<char, 0x600> manager{};
    int32_t printed_ms = -1;
    std::vector<std::string> faults;
};

Fake g_fake;

void fake_lock(void* lock)
{
    g_fake.calls.push_back(lock == &g_fake.lock_object ? "lock" : "lock?");
    ++g_fake.lock_depth;
}

void fake_unlock(void* lock)
{
    g_fake.calls.push_back(lock == &g_fake.lock_object ? "unlock" : "unlock?");
    --g_fake.lock_depth;
}

void* fake_manager()
{
    return g_fake.has_manager ? g_fake.manager.data() : nullptr;
}

char* slot_of(void* manager)
{
    return static_cast<char*>(manager) + objective_slot_offset;
}

void copy_into_slot(void* manager, const char* text)
{
    const std::size_t length = std::min(std::strlen(text), objective_slot_size - 1u);
    std::memcpy(slot_of(manager), text, length);
    slot_of(manager)[length] = '\0';
}

void fake_set_text(void* manager, const char* text)
{
    g_fake.calls.push_back(manager == g_fake.manager.data() ? "set_text" : "set_text?");
    if (g_fake.fault_in_set_text) {
#if defined(_WIN32) && defined(_MSC_VER)
        volatile int* null_ptr = nullptr;
        *null_ptr = 1;
#endif
    }
    copy_into_slot(manager, text);
}

void fake_print(void* manager, int32_t ms)
{
    g_fake.calls.push_back(manager == g_fake.manager.data() ? "print" : "print?");
    g_fake.printed_ms = ms;
}

void fake_clear(void* manager)
{
    g_fake.calls.push_back(manager == g_fake.manager.data() ? "clear" : "clear?");
    slot_of(manager)[0] = '\0';
}

bool fake_thread_ready() noexcept
{
    return g_fake.thread_ok;
}

void fake_on_fault(const char* step, const void*, const FaultReport&) noexcept
{
    g_fake.faults.emplace_back(step);
}

void reset_fake()
{
    g_fake = Fake{};
}

std::string slot()
{
    return slot_of(g_fake.manager.data());
}

void put_slot(const char* words)
{
    copy_into_slot(g_fake.manager.data(), words);
}

void make_native(ObjectiveTextNative& native)
{
    native.game.native_lock = &g_fake.lock_object;
    native.game.lock = fake_lock;
    native.game.unlock = fake_unlock;
    native.game.manager = fake_manager;
    native.game.set_text = fake_set_text;
    native.game.print = fake_print;
    native.game.clear = fake_clear;
    native.thread_ready = fake_thread_ready;
    native.on_fault = fake_on_fault;
}

struct Result {
    vise_status_t status = VISE_OK;
    uint64_t value = 0u;
};

Result show(ObjectiveTextNative& native, const char* words, int32_t ms)
{
    NativeCallContext ctx;
    ctx.push_ptr(words);
    ctx.push_i32(ms);
    const vise_status_t status = objective_show_native(&native, ctx);
    return {status, ctx.return_u64(0)};
}

Result clear(ObjectiveTextNative& native, uint64_t id)
{
    NativeCallContext ctx;
    ctx.push_u64(id);
    const vise_status_t status = objective_clear_native(&native, ctx);
    return {status, ctx.return_u64(0)};
}

bool test_shows_on_an_empty_line()
{
    reset_fake();
    ObjectiveTextNative native;
    make_native(native);
    const Result shown = show(native, "Walk away to flag down help.", 8000);
    CHECK(shown.status == VISE_OK);
    CHECK(shown.value != 0u);
    const std::vector<std::string> expected = {"lock", "set_text", "print", "unlock"};
    CHECK(g_fake.calls == expected);
    CHECK(g_fake.lock_depth == 0);
    CHECK(slot() == "Walk away to flag down help.");
    CHECK(g_fake.printed_ms == 8000);
    CHECK(g_fake.faults.empty());
    return true;
}

bool test_replaces_its_own_words()
{
    reset_fake();
    ObjectiveTextNative native;
    make_native(native);
    const Result first = show(native, "First", 0);
    const Result second = show(native, "Second", 5000);
    CHECK(first.value != 0u && second.value != 0u && first.value != second.value);
    CHECK(slot() == "Second");
    CHECK(g_fake.printed_ms == 5000);

    g_fake.calls.clear();
    const Result stale = clear(native, first.value);
    CHECK(stale.status == VISE_OK && stale.value == 0u);
    CHECK(g_fake.calls.empty());
    CHECK(slot() == "Second");

    const Result current = clear(native, second.value);
    CHECK(current.status == VISE_OK && current.value == 1u);
    const std::vector<std::string> expected = {"lock", "clear", "unlock"};
    CHECK(g_fake.calls == expected);
    CHECK(slot().empty());

    g_fake.calls.clear();
    const Result again = clear(native, second.value);
    CHECK(again.status == VISE_OK && again.value == 0u);
    CHECK(g_fake.calls.empty());
    return true;
}

bool test_leaves_the_games_objective_alone()
{
    reset_fake();
    ObjectiveTextNative native;
    make_native(native);
    put_slot("Go to the safehouse.");
    const Result refused = show(native, "Ours", 4000);
    CHECK(refused.status == VISE_OK && refused.value == 0u);
    const std::vector<std::string> expected = {"lock", "unlock"};
    CHECK(g_fake.calls == expected);
    CHECK(slot() == "Go to the safehouse.");
    CHECK(g_fake.printed_ms == -1);
    return true;
}

bool test_gives_way_when_the_game_takes_the_line()
{
    reset_fake();
    ObjectiveTextNative native;
    make_native(native);
    const Result ours = show(native, "Ours", 0);
    CHECK(ours.value != 0u);
    put_slot("Go to the safehouse.");

    g_fake.calls.clear();
    const Result refused = show(native, "Ours again", 0);
    CHECK(refused.status == VISE_OK && refused.value == 0u);
    CHECK(slot() == "Go to the safehouse.");

    const Result cleared = clear(native, ours.value);
    CHECK(cleared.status == VISE_OK && cleared.value == 0u);
    CHECK(slot() == "Go to the safehouse.");
    for (const auto& call : g_fake.calls)
        CHECK(call != "clear" && call != "set_text");
    return true;
}

bool test_the_game_clearing_its_line_ends_ownership()
{
    reset_fake();
    ObjectiveTextNative native;
    make_native(native);
    const Result ours = show(native, "Ours", 0);
    put_slot("");
    g_fake.calls.clear();
    const Result cleared = clear(native, ours.value);
    CHECK(cleared.status == VISE_OK && cleared.value == 0u);
    const std::vector<std::string> expected = {"lock", "unlock"};
    CHECK(g_fake.calls == expected);

    const Result next = show(native, "Next", 0);
    CHECK(next.value != 0u);
    CHECK(slot() == "Next");
    return true;
}

bool test_no_manager_yet()
{
    reset_fake();
    ObjectiveTextNative native;
    make_native(native);
    g_fake.has_manager = false;
    const Result refused = show(native, "Ours", 0);
    CHECK(refused.status == VISE_OK && refused.value == 0u);
    const std::vector<std::string> expected = {"lock", "unlock"};
    CHECK(g_fake.calls == expected);
    CHECK(g_fake.lock_depth == 0);
    return true;
}

bool test_bad_arguments_touch_nothing()
{
    reset_fake();
    ObjectiveTextNative native;
    make_native(native);
    const auto refused = [&](NativeCallContext& ctx, bool showing) {
        const vise_status_t status = showing ? objective_show_native(&native, ctx)
                                             : objective_clear_native(&native, ctx);
        return status == VISE_ERR_INVALID_ARG && g_fake.calls.empty();
    };

    NativeCallContext few;
    few.push_ptr("x");
    CHECK(refused(few, true));

    NativeCallContext many;
    many.push_ptr("x");
    many.push_i32(0);
    many.push_i32(0);
    CHECK(refused(many, true));

    NativeCallContext clear_many;
    clear_many.push_u64(1u);
    clear_many.push_u64(2u);
    CHECK(refused(clear_many, false));

    const std::string longest(objective_text_max, 'a');
    const std::string too_long(objective_text_max + 1u, 'a');
    for (const char* words : {static_cast<const char*>(nullptr), "", "line\nbreak", "del\x7F",
                              too_long.c_str()}) {
        NativeCallContext ctx;
        ctx.push_ptr(words);
        ctx.push_i32(0);
        CHECK(refused(ctx, true));
    }
    for (const int32_t ms : {-1, objective_max_ms + 1}) {
        NativeCallContext ctx;
        ctx.push_ptr("x");
        ctx.push_i32(ms);
        CHECK(refused(ctx, true));
    }

    CHECK(show(native, longest.c_str(), objective_max_ms).value != 0u);
    CHECK(slot() == longest);
    CHECK(show(native, "CAF\xC3\x89", 0).value != 0u);
    CHECK(slot() == "CAF\xC3\x89");
    return true;
}

bool test_wrong_thread()
{
    reset_fake();
    ObjectiveTextNative native;
    make_native(native);
    const Result ours = show(native, "Ours", 0);
    g_fake.calls.clear();
    g_fake.thread_ok = false;
    CHECK(show(native, "x", 0).status == VISE_ERR_UNAVAILABLE);
    CHECK(clear(native, ours.value).status == VISE_ERR_UNAVAILABLE);
    CHECK(g_fake.calls.empty());
    CHECK(!native.disabled.load());
    return true;
}

bool test_not_set_up()
{
    reset_fake();
    ObjectiveTextNative native;
    native.thread_ready = fake_thread_ready;
    CHECK(show(native, "x", 0).status == VISE_ERR_INTERNAL);
    CHECK(clear(native, 1u).status == VISE_ERR_INTERNAL);
    NativeCallContext ctx;
    CHECK(objective_show_native(nullptr, ctx) == VISE_ERR_INTERNAL);
    CHECK(objective_clear_native(nullptr, ctx) == VISE_ERR_INTERNAL);
    CHECK(g_fake.calls.empty());
    return true;
}

bool test_fault_unlocks_and_disables()
{
#if defined(_WIN32) && defined(_MSC_VER)
    reset_fake();
    ObjectiveTextNative native;
    make_native(native);
    g_fake.fault_in_set_text = true;
    CHECK(show(native, "x", 0).status == VISE_ERR_INTERNAL);
    CHECK(g_fake.calls.back() == "unlock");
    CHECK(g_fake.lock_depth == 0);
    CHECK(g_fake.faults == std::vector<std::string>{"show"});
    CHECK(native.disabled.load());

    g_fake.calls.clear();
    CHECK(show(native, "x", 0).status == VISE_ERR_UNAVAILABLE);
    CHECK(clear(native, 1u).status == VISE_ERR_UNAVAILABLE);
    CHECK(g_fake.calls.empty());
#endif
    return true;
}

bool test_resolve()
{
    ObjectiveTextHook hook{};
    hook.native_lock = 0x100;
    hook.lock = 0x200;
    hook.unlock = 0x300;
    hook.manager = 0x400;
    hook.set_text = 0x500;
    hook.print = 0x600;
    hook.clear = 0x700;

    ObjectiveTextGame game{};
    CHECK(resolve_objective_text(hook, 0x140000000ull, 0x1000u, game));
    CHECK(game.native_lock == reinterpret_cast<void*>(uintptr_t{0x140000100ull}));
    CHECK(reinterpret_cast<uintptr_t>(game.lock) == uintptr_t{0x140000200ull});
    CHECK(reinterpret_cast<uintptr_t>(game.unlock) == uintptr_t{0x140000300ull});
    CHECK(reinterpret_cast<uintptr_t>(game.manager) == uintptr_t{0x140000400ull});
    CHECK(reinterpret_cast<uintptr_t>(game.set_text) == uintptr_t{0x140000500ull});
    CHECK(reinterpret_cast<uintptr_t>(game.print) == uintptr_t{0x140000600ull});
    CHECK(reinterpret_cast<uintptr_t>(game.clear) == uintptr_t{0x140000700ull});

    ObjectiveTextGame untouched{};
    CHECK(!resolve_objective_text(hook, 0x140000000ull, 0x700u, untouched));
    CHECK(untouched.clear == nullptr);
    hook.manager = 0u;
    CHECK(!resolve_objective_text(hook, 0x140000000ull, 0x1000u, untouched));
    CHECK(untouched.manager == nullptr);

    // Reject null image_base, zero image_size, and 64-bit address wraparound.
    hook.manager = 0x400u;
    CHECK(!resolve_objective_text(hook, 0ull, 0x1000u, untouched));
    CHECK(!resolve_objective_text(hook, 0x140000000ull, 0u, untouched));
    CHECK(!resolve_objective_text(hook, UINT64_MAX - 0x500ull, 0x1000u, untouched));
    CHECK(untouched.manager == nullptr);
    return true;
}

bool test_null_lock_and_64bit_clear_id_rejected()
{
    reset_fake();
    ObjectiveTextNative missing_lock;
    make_native(missing_lock);
    missing_lock.game.native_lock = nullptr;
    CHECK(show(missing_lock, "x", 0).status == VISE_ERR_INTERNAL);
    CHECK(clear(missing_lock, 1u).status == VISE_ERR_INTERNAL);
    CHECK(g_fake.calls.empty());

    reset_fake();
    ObjectiveTextNative native;
    make_native(native);
    const Result ours = show(native, "Keep active", 0);
    CHECK(ours.status == VISE_OK && ours.value != 0u);

    // Upper 32 bits set must not truncate and clear the active objective.
    g_fake.calls.clear();
    const uint64_t bogus_wide_id = (uint64_t{1u} << 32u) | ours.value;
    const Result ignored = clear(native, bogus_wide_id);
    CHECK(ignored.status == VISE_OK && ignored.value == 0u);
    CHECK(g_fake.calls.empty());
    CHECK(slot() == "Keep active");

    // Exact ID still clears cleanly.
    const Result cleared = clear(native, ours.value);
    CHECK(cleared.status == VISE_OK && cleared.value == 1u);
    CHECK(slot().empty());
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
        {"shows_on_an_empty_line", test_shows_on_an_empty_line},
        {"replaces_its_own_words", test_replaces_its_own_words},
        {"leaves_the_games_objective_alone", test_leaves_the_games_objective_alone},
        {"gives_way_when_the_game_takes_the_line", test_gives_way_when_the_game_takes_the_line},
        {"the_game_clearing_its_line_ends_ownership",
         test_the_game_clearing_its_line_ends_ownership},
        {"no_manager_yet", test_no_manager_yet},
        {"bad_arguments_touch_nothing", test_bad_arguments_touch_nothing},
        {"wrong_thread", test_wrong_thread},
        {"not_set_up", test_not_set_up},
        {"fault_unlocks_and_disables", test_fault_unlocks_and_disables},
        {"resolve", test_resolve},
        {"null_lock_and_64bit_clear_id_rejected", test_null_lock_and_64bit_clear_id_rejected},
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
