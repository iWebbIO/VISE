#include <vise/code_locator.hpp>
#include <vise/game_watchdog.hpp>
#include <vise/profile.hpp>

#include "profile_fixture_config.hpp"

#include <array>
#include <atomic>
#include <cstddef>
#include <thread>
#include <cstdint>
#include <cstdio>
#include <cstring>
#include <filesystem>
#include <vector>

namespace {

#define CHECK(...)                                                                \
    do {                                                                          \
        if (!(__VA_ARGS__)) {                                                     \
            std::fprintf(stderr, "%s:%d: %s\n", __func__, __LINE__, #__VA_ARGS__); \
            return false;                                                         \
        }                                                                         \
    } while (false)

bool test_stop_sets_only_bit_zero()
{
    CHECK(!vise::core::stop_game_watchdog(nullptr));

    std::array<std::uint8_t, 3> bytes{0xAAu, 0x80u, 0x55u};
    CHECK(vise::core::stop_game_watchdog(&bytes[1]));
    CHECK(bytes[0] == 0xAAu);
    CHECK(bytes[1] == 0x81u);
    CHECK(bytes[2] == 0x55u);

    // Already asked to stop: stays as it is.
    CHECK(vise::core::stop_game_watchdog(&bytes[1]));
    CHECK(bytes[1] == 0x81u);
    return true;
}

// The shipped 1.0.2.1 pattern finds the byte the watchdog loop reads: the
// loop's `mov al, [rip+disp32]` resolves to the quit flag.
bool test_profile_pattern_finds_the_flag()
{
    const auto loaded =
        vise::core::load_profile_file(std::filesystem::path(sample_profile_path));
    CHECK(loaded.error == vise::core::ProfileError::none);
    CHECK(loaded.profile.game_watchdog.has_value());

    // The watchdog loop's first check, as the game holds it (rva 0x02215AB8 in
    // 1.0.2.1), moved to rva 0x120 and pointed at a flag at rva 0x800.
    std::vector<std::byte> image(0x1000u, std::byte{0xCCu});
    const std::uint8_t code[] = {
        0x8Au, 0x05u, 0x00u, 0x00u, 0x00u, 0x00u, // mov al, [rip+disp32]
        0xA8u, 0x01u,                             // test al, 1
        0x0Fu, 0x85u, 0x08u, 0x03u, 0x00u, 0x00u, // jne (leave the thread)
        0x41u, 0xBFu, 0xFFu, 0xFFu, 0xFFu, 0x0Fu, // mov r15d, 0x0FFFFFFF
        0xBDu, 0x1Eu, 0x00u, 0x00u, 0x00u,       // mov ebp, 30
    };
    constexpr std::uint32_t code_rva = 0x120u;
    constexpr std::uint32_t flag_rva = 0x800u;
    const std::int32_t disp = static_cast<std::int32_t>(flag_rva) -
                              static_cast<std::int32_t>(code_rva + 6u);
    std::memcpy(image.data() + code_rva, code, sizeof(code));
    std::memcpy(image.data() + code_rva + 2u, &disp, sizeof(disp));

    const std::array<vise::core::CodeRange, 1> ranges{vise::core::CodeRange{0x100u, 0x200u}};
    const vise::core::LocatorImage view{image, ranges};
    const auto located = vise::core::locate_code(loaded.profile.game_watchdog->locate, view);
    CHECK(located.ok);
    const auto rva = located.rva(vise::core::game_watchdog_locate_step);
    CHECK(rva.has_value());
    CHECK(*rva == flag_rva);

    // The same code without the 30-check count is not the watchdog.
    image[code_rva + 21u] = std::byte{0x1Fu};
    CHECK(!vise::core::locate_code(loaded.profile.game_watchdog->locate, view).ok);
    return true;
}

bool test_stop_preserves_concurrent_upper_bits()
{
    std::uint8_t flag = 0x20u;
    std::atomic<bool> start{false};

    std::thread updater([&]() {
        while (!start.load(std::memory_order_acquire)) {
        }
        std::atomic_ref<std::uint8_t> atomic_flag(flag);
        for (int i = 0; i < 4000; ++i) {
            atomic_flag.fetch_or(std::uint8_t{0x40u}, std::memory_order_acq_rel);
            atomic_flag.fetch_and(std::uint8_t{0xBFu}, std::memory_order_acq_rel);
        }
        atomic_flag.fetch_or(std::uint8_t{0x80u}, std::memory_order_acq_rel);
    });

    start.store(true, std::memory_order_release);
    for (int i = 0; i < 4000; ++i) {
        CHECK(vise::core::stop_game_watchdog(&flag));
    }
    updater.join();

    // Bit 0 (set by stop_game_watchdog), bit 5 (initial), and bit 7 (final
    // concurrent update) must all remain set with no lost updates.
    CHECK((flag & 0x01u) == 0x01u);
    CHECK((flag & 0x20u) == 0x20u);
    CHECK((flag & 0x80u) == 0x80u);
    CHECK((flag & 0x40u) == 0x00u);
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
        {"stop_sets_only_bit_zero", &test_stop_sets_only_bit_zero},
        {"profile_pattern_finds_the_flag", &test_profile_pattern_finds_the_flag},
        {"stop_preserves_concurrent_upper_bits", &test_stop_preserves_concurrent_upper_bits},
    };
    int failed = 0;
    for (const auto& test : tests) {
        if (!test.fn()) {
            std::fprintf(stderr, "FAILED: %s\n", test.name);
            ++failed;
        }
    }
    if (failed != 0)
        return 1;
    std::printf("game_watchdog tests passed\n");
    return 0;
}
